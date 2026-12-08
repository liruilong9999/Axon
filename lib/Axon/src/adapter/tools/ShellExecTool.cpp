/**
 * @file   ShellExecTool.cpp
 * @brief  内置工具 `shell_exec` 的实现（系统 shell 单命令、有界轮询、进程树终止、环境白名单）。
 *
 * 设计依据：03 分册 §5.4.1～§5.4.5、§8.3 的 T-21/T-22/T-23/T-34/T-36、04 分册 §5.2。
 *
 * 等待循环（03 §5.4.3，每轮 ≤100 ms）：
 * 1. 读走 stdout / stderr 的可用数据（累计超限后继续读但丢弃，避免子进程写满管道死锁）；
 * 2. 检查协作式取消标志 → 终止进程树，返回 `ToolCancelled`；
 * 3. 检查 `QElapsedTimer` 超时 → 终止进程树，返回 `ToolTimeout`；
 * 4. 进程结束后退出循环，排空剩余输出。
 *
 * 进程树终止（03 §5.4.2）：
 * - Windows：`taskkill /T /F /PID <pid>` 后 `terminate()`，宽限 2 s 仍不退再 `kill()`；
 * - Unix：启动时用 `setsid` 包装（可用时），终止时先对进程组 `kill(-pid, SIGTERM)`，
 *   再 `terminate()`/`kill()`；`setsid` 不可用时退化为只杀直接子进程（残余风险见 03 §9.1）。
 *
 * 环境变量（03 §5.4.4）：`inheritEnv=false`（默认）时只透传 `envPassthrough` 白名单，
 * 并额外丢弃名字匹配 `API_KEY|TOKEN|SECRET|PASSWORD|CREDENTIAL|PRIVATE` 的变量；
 * `inheritEnv=true` 时按宿主显式选择继承（残余风险由宿主承担）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "ShellExecTool.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonValue>
#include <QtCore/QProcess>
#include <QtCore/QProcessEnvironment>
#include <QtCore/QRegularExpression>
#include <QtCore/QStandardPaths>
#include <QtCore/QStringList>

#include <Axon/Error.h>

#ifndef Q_OS_WIN
#include <signal.h>
#endif

#include "PathGuard.h"
#include "internal/AxonLog.h"

namespace axon {

namespace {

/// 超时的合法下限（毫秒；与 ToolsConfig::Shell::timeoutMs 的配置校验口径一致）
const int kMinTimeoutMs = 1000;

/// 超时的合法上限（毫秒；03 分册 §5.4.2 的硬上限 10 min）
const int kMaxTimeoutMs = 10 * 60 * 1000;

/// 每路输出上限的合法下限（字节）
const int kMinOutputBytes = 1024;

/// 每路输出上限的合法上限（字节；03 分册 §5.4.3 的硬上限 1 MiB）
const int kMaxOutputBytes = 1024 * 1024;

/// 等待循环单次轮询时长（毫秒；03 §5.4.3 规定的 100 ms 量级）
const int kWaitSliceMs = 100;

/// 等待进程启动的上限（毫秒）
const int kStartWaitMs = 5000;

/// terminate() 之后的宽限期（毫秒；03 §5.4.2 的 2 s）
const int kTerminateGraceMs = 2000;

/// kill() 之后的收尾等待（毫秒）
const int kKillWaitMs = 1000;

/**
 * @brief 把一块输出追加到缓冲区，超过上限后只截断、不再累计。
 * @param[in,out] pTarget     累计缓冲区
 * @param[in]     chunk       本次读到的数据
 * @param[in]     limitBytes  每路输出上限
 * @param[in,out] pTruncated  是否已经发生截断
 */
void appendLimited(QByteArray *pTarget, const QByteArray &chunk, int limitBytes, bool *pTruncated)
{
    if ((nullptr == pTarget) || (true == chunk.isEmpty()))
    {
        return;
    }
    if (true == *pTruncated)
    {
        // 已截断：继续读走数据（排空管道），但不再累计
        return;
    }

    const int room = limitBytes - pTarget->size();
    if (room <= 0)
    {
        *pTruncated = true;
        return;
    }
    if (chunk.size() <= room)
    {
        pTarget->append(chunk);
        return;
    }
    pTarget->append(chunk.left(room));
    *pTruncated = true;
}

/**
 * @brief 构造子进程环境：白名单透传 + 疑似密钥名过滤。
 *
 * 无论白名单怎么配，名字匹配 `API_KEY|TOKEN|SECRET|PASSWORD|CREDENTIAL|PRIVATE`
 * 的变量都不会进入子进程（03 §5.4.4 的兜底）。宿主环境里不存在的变量自动跳过。
 *
 * @param[in] passthroughEntries 允许透传的变量名列表
 * @return 子进程环境（空环境表示什么都不传）
 */
QProcessEnvironment whitelistedEnvironment(const QStringList &passthroughEntries)
{
    static const QRegularExpression kSecretNamePattern(
        QString("API_KEY|TOKEN|SECRET|PASSWORD|CREDENTIAL|PRIVATE"),
        QRegularExpression::CaseInsensitiveOption);

    const QProcessEnvironment hostEnvironment = QProcessEnvironment::systemEnvironment();
    QProcessEnvironment childEnvironment;

    for (const QString &name : passthroughEntries)
    {
        if (true == name.isEmpty())
        {
            continue;
        }
        // 白名单误配兜底：疑似密钥名一律不传（03 §5.4.4）
        if (true == kSecretNamePattern.match(name).hasMatch())
        {
            continue;
        }
        if (false == hostEnvironment.contains(name))
        {
            continue;
        }
        childEnvironment.insert(name, hostEnvironment.value(name));
    }
    return childEnvironment;
}

/**
 * @brief 终止子进程（含进程树）并做有界收尾。
 * @param[in,out] process           已在运行的子进程
 * @param[in]     wrappedWithSetsid Unix 下是否用 setsid 包装过（决定能否按进程组终止）
 */
void terminateProcessTree(QProcess &process, bool wrappedWithSetsid)
{
    if (QProcess::NotRunning == process.state())
    {
        return;
    }

#ifdef Q_OS_WIN
    Q_UNUSED(wrappedWithSetsid);
    // QProcess::kill() 只杀直接子进程（cmd.exe），孙进程（如 ping）会残留 → 用 taskkill /T
    const int kTaskkillWaitMs = 2000;
    const qint64 processId = process.processId();
    if (processId > 0)
    {
        QProcess killer;
        QStringList killerArguments;
        killerArguments << QString("/T") << QString("/F") << QString("/PID")
                        << QString::number(processId);
        killer.start(QString("taskkill"), killerArguments);
        if (false == killer.waitForFinished(kTaskkillWaitMs))
        {
            killer.kill();
            (void) killer.waitForFinished(kKillWaitMs);
        }
    }
#else
    const qint64 processId = process.processId();
    if ((true == wrappedWithSetsid) && (processId > 0))
    {
        // setsid 使子进程成为新进程组组长：负 PID = 向整个进程组发信号
        (void) ::kill(-static_cast<pid_t>(processId), SIGTERM);
    }
#endif

    process.terminate();
    if (true == process.waitForFinished(kTerminateGraceMs))
    {
        return;
    }
    process.kill();
    (void) process.waitForFinished(kKillWaitMs);
}

/**
 * @brief 统一的失败收口：填 Error 并返回 false。
 * @param[out] error   错误出参
 * @param[in]  code    错误码
 * @param[in]  message 中文短句（不含命令原文与绝对路径，03 §5.7）
 * @param[in]  detail  诊断细节（只进日志），可为空
 * @return 恒为 false
 */
bool failShell(Error *error, ErrorCode code, const QString &message,
               const QString &detail = QString())
{
    *error = Error();
    error->code = code;
    error->message = message;
    error->detail = detail;
    return false;
}

} // namespace

ShellExecTool::ShellExecTool(const ToolsConfig::Shell &config, const QString &workspaceRoot)
    : m_config(config)
    , m_workspaceRoot(workspaceRoot)
{
}

QString ShellExecTool::name() const
{
    return QString("shell_exec");
}

QString ShellExecTool::description() const
{
    return QString("在工作目录围栏内执行一条 shell 命令，返回退出码与标准输出/标准错误；"
                   "超时与输出均有上限，命令不能越出工作目录");
}

QJsonObject ShellExecTool::parametersSchema() const
{
    QJsonObject commandProperty;
    commandProperty.insert(QString("type"), QString("string"));
    commandProperty.insert(QString("description"), QString("要执行的完整 shell 命令（单条字符串）"));

    QJsonObject properties;
    properties.insert(QString("command"), commandProperty);

    // cwd 默认不允许：只有显式开启 allowCwdOverride 才把参数暴露给模型（03 §5.4.5）
    if (true == m_config.allowCwdOverride)
    {
        QJsonObject cwdProperty;
        cwdProperty.insert(QString("type"), QString("string"));
        cwdProperty.insert(QString("description"), QString("工作目录（相对围栏根），默认使用围栏根"));
        properties.insert(QString("cwd"), cwdProperty);
    }

    QJsonArray required;
    required.append(QString("command"));

    QJsonObject schema;
    schema.insert(QString("type"), QString("object"));
    schema.insert(QString("properties"), properties);
    schema.insert(QString("required"), required);
    schema.insert(QString("additionalProperties"), false);
    return schema;
}

int ShellExecTool::effectiveTimeoutMs() const
{
    int timeoutMs = m_config.timeoutMs;
    // 配置理论上已校验；这里按硬边界钳制，避免手改值对象绕过校验
    if (timeoutMs < kMinTimeoutMs)
    {
        timeoutMs = kMinTimeoutMs;
    }
    if (timeoutMs > kMaxTimeoutMs)
    {
        timeoutMs = kMaxTimeoutMs;
    }
    return timeoutMs;
}

int ShellExecTool::effectiveMaxOutputBytes() const
{
    int limit = m_config.maxOutputBytes;
    if (limit < kMinOutputBytes)
    {
        limit = kMinOutputBytes;
    }
    if (limit > kMaxOutputBytes)
    {
        limit = kMaxOutputBytes;
    }
    return limit;
}

bool ShellExecTool::execute(const QJsonObject &arguments, ToolContext &context,
                            ToolResult *result, Error *error)
{
    if ((nullptr == result) || (nullptr == error))
    {
        if (nullptr != error)
        {
            *error = Error();
            error->code = ErrorCode::InvalidArgument;
            error->message = QString("工具执行出参为空（内部误用）");
        }
        return false;
    }

    *result = ToolResult();
    *error = Error();

    internal::AxonLog log(LogLevel::Info);

    // ---------- 1) 参数校验：只有单一 command 字符串 ----------
    const QJsonValue commandValue = arguments.value(QString("command"));
    if (false == commandValue.isString())
    {
        return failShell(error, ErrorCode::ToolInvalidArguments,
                         QString("参数 command 缺失或不是字符串"));
    }
    const QString command = commandValue.toString();
    if (true == command.trimmed().isEmpty())
    {
        return failShell(error, ErrorCode::ToolInvalidArguments,
                         QString("参数 command 不能为空"));
    }

    // ---------- 2) 围栏可用性：空围栏 → 不启动子进程（T-36，fail-closed） ----------
    const PathGuard guard(m_workspaceRoot);
    if (false == guard.isUsable())
    {
        log.warning(QString("axon.tool"), QString("shell_exec 拒绝执行：工作目录围栏不可用"));
        return failShell(error, ErrorCode::ToolPathInvalid,
                         QString("工作目录围栏未配置或不可用，shell_exec 不可用"));
    }

    // ---------- 3) 工作目录：默认围栏根；cwd 参数需显式开启并过围栏校验 ----------
    QString workingDirectory = guard.rootPath();
    if (true == arguments.contains(QString("cwd")))
    {
        const QJsonValue cwdValue = arguments.value(QString("cwd"));
        if (false == cwdValue.isString())
        {
            return failShell(error, ErrorCode::ToolInvalidArguments,
                             QString("参数 cwd 不是字符串"));
        }
        if (false == m_config.allowCwdOverride)
        {
            return failShell(error, ErrorCode::ToolInvalidArguments,
                             QString("未允许模型指定工作目录（cwd）"));
        }
        QString canonicalCwd;
        if (false == guard.resolve(cwdValue.toString(), false, &canonicalCwd, error))
        {
            return false;
        }
        if (false == QFileInfo(canonicalCwd).isDir())
        {
            return failShell(error, ErrorCode::ToolPathInvalid,
                             QString("指定的工作目录不是目录"));
        }
        workingDirectory = canonicalCwd;
    }

    // ---------- 4) 取消检查点（启动子进程前） ----------
    if (true == context.isCancellationRequested())
    {
        return failShell(error, ErrorCode::ToolCancelled, QString("命令执行已取消"));
    }

    const int timeoutMs = effectiveTimeoutMs();
    const int maxOutputBytes = effectiveMaxOutputBytes();

    // ---------- 5) 命令构造：单一 command 经系统 shell（R-8） ----------
    QString program;
    QStringList programArguments;
#ifndef Q_OS_WIN
    bool wrappedWithSetsid = false;
#endif

#ifdef Q_OS_WIN
    program = QString("cmd.exe");
    programArguments << QString("/c") << command;
#else
    const QString setsidPath = QStandardPaths::findExecutable(QString("setsid"));
    if (true == setsidPath.isEmpty())
    {
        // setsid 不可用：退化为只杀直接子进程（03 §5.4.2 的已知残余风险）
        program = QString("/bin/sh");
        programArguments << QString("-c") << command;
    }
    else
    {
        program = setsidPath;
        programArguments << QString("/bin/sh") << QString("-c") << command;
        wrappedWithSetsid = true;
    }
#endif

    QProcess process;
    process.setWorkingDirectory(workingDirectory);
    // inheritEnv=false（默认）时用白名单环境替换宿主环境，防止密钥经 echo/env 泄漏（T-23）
    if (false == m_config.inheritEnv)
    {
        process.setProcessEnvironment(whitelistedEnvironment(m_config.envPassthrough));
    }

    process.start(program, programArguments);
    if (false == process.waitForStarted(kStartWaitMs))
    {
        log.warning(QString("axon.tool"), QString("shell_exec 启动失败"));
        return failShell(error, ErrorCode::ToolExecutionFailed, QString("命令启动失败"),
                         process.errorString());
    }

    // ---------- 6) 有界等待循环：边等边排空管道（03 §5.4.3） ----------
    QElapsedTimer timer;
    timer.start();

    QByteArray standardOutput;
    QByteArray standardError;
    bool outputTruncated = false;
    bool errorTruncated = false;
    bool timedOut = false;
    bool cancelled = false;

    while (true)
    {
        // 6.1 协作式取消：工具线程轮询，Client 线程置位（QAtomicInt，04 §5.4）
        if (true == context.isCancellationRequested())
        {
            cancelled = true;
            break;
        }
        // 6.2 超时
        if (timer.elapsed() > static_cast<qint64>(timeoutMs))
        {
            timedOut = true;
            break;
        }
        // 6.3 进程已结束：退出循环，再统一排空
        if (QProcess::NotRunning == process.state())
        {
            break;
        }
        // 6.4 有界轮询 + 立刻读走可用数据（不读会写满管道导致死锁）
        (void) process.waitForReadyRead(kWaitSliceMs);
        appendLimited(&standardOutput, process.readAllStandardOutput(), maxOutputBytes,
                      &outputTruncated);
        appendLimited(&standardError, process.readAllStandardError(), maxOutputBytes,
                      &errorTruncated);
    }

    // ---------- 7) 超时/取消：终止进程树并映射错误码 ----------
    if ((true == cancelled) || (true == timedOut))
    {
#ifdef Q_OS_WIN
        terminateProcessTree(process, false);
#else
        terminateProcessTree(process, wrappedWithSetsid);
#endif
        // 排空并丢弃（避免残留数据影响后续调用；结果不再使用）
        (void) process.readAllStandardOutput();
        (void) process.readAllStandardError();

        if (true == cancelled)
        {
            log.info(QString("axon.tool"), QString("shell_exec 被取消，已终止进程树"));
            return failShell(error, ErrorCode::ToolCancelled, QString("命令执行已取消"));
        }
        log.warning(QString("axon.tool"),
                    QString("shell_exec 超时（%1 毫秒），已终止进程树").arg(timeoutMs));
        return failShell(error, ErrorCode::ToolTimeout,
                         QString("命令执行超时（%1 毫秒）").arg(timeoutMs));
    }

    // ---------- 8) 正常结束：排空剩余输出 + 退出码 ----------
    (void) process.waitForFinished(kKillWaitMs);
    appendLimited(&standardOutput, process.readAllStandardOutput(), maxOutputBytes, &outputTruncated);
    appendLimited(&standardError, process.readAllStandardError(), maxOutputBytes, &errorTruncated);

    if (QProcess::NormalExit != process.exitStatus())
    {
        // 崩溃/被信号终止：不是"命令执行完成"，按失败收口
        log.warning(QString("axon.tool"), QString("shell_exec 异常结束（非正常退出）"));
        return failShell(error, ErrorCode::ToolExecutionFailed,
                         QString("命令异常结束（进程崩溃或被信号终止）"), process.errorString());
    }

    const int exitCode = process.exitCode();
    // 非零退出码也算执行成功（T-34）：模型据此判断成败，避免把 stderr 丢掉
    QString text = QString("退出码：%1").arg(exitCode);
    if (false == standardOutput.isEmpty())
    {
        text += QString("\n标准输出：\n") + QString::fromUtf8(standardOutput);
    }
    if (false == standardError.isEmpty())
    {
        text += QString("\n标准错误：\n") + QString::fromUtf8(standardError);
    }
    if ((true == outputTruncated) || (true == errorTruncated))
    {
        text += QString("\n[输出已截断：每路上限 %1 字节]").arg(maxOutputBytes);
    }

    result->text = text;
    result->meta.insert(QString("exitCode"), exitCode);
    result->meta.insert(QString("truncated"), (true == outputTruncated) || (true == errorTruncated));
    result->meta.insert(QString("durationMs"), static_cast<double>(timer.elapsed()));

    log.debug(QString("axon.tool"),
              QString("shell_exec 完成：退出码=%1，耗时=%2 毫秒")
                  .arg(exitCode)
                  .arg(timer.elapsed()));
    return true;
}

} // namespace axon
