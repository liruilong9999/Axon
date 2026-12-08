/**
 * @file   main.cpp
 * @brief  Tool 示例：注册自定义工具、启用内置 `os_info`、工具调用事件与宿主确认。
 *
 * 设计依据：docs/design_zh.md §5、03 分册 §3/§5.5/§7.4、04 分册 §2.5/§5.1。
 *
 * 演示要点（只读公开 API：`<Axon/...>` 13 个头 + example 自己的装配头）：
 * - 自定义工具：`EchoTool : axon::Tool`（公开端口），注册后必须显式 `setToolEnabled`；
 * - 内置工具：`os_info` 由配置 `tools.osInfo.enabled=true` 触发组合根创建并注册，
 *   再经 `Client::setToolEnabled()` 打开（注册即默认关闭，03 §2.3）；
 * - 确认链路：`ConsoleApprovalHandler` 实现 `ToolApprovalHandler`，打印 toolName/arguments
 *   并自动 `complete(true)`（真实宿主必须弹窗或异步询问，拒绝时传 false；库 fail-closed）；
 * - 事件：`toolCallStarted` / `toolCallFinished` / `toolApprovalRequested` 与最终文本；
 * - 确认只在策略要求确认的调用上触发（`shell_exec` + requireConfirmationForShell、
 *   `file_write` + requireConfirmationForWrite 或危险命令 AskHost 档）。本示例默认只开
 *   `os_info`/`echo_tool`，因此 handler 通常不会被回调；宿主打开上述策略后即可看到确认链路。
 * - 生命周期：`Client` 在 `Session`/`Request` 之后析构，且析构发生在事件循环退出之后。
 *
 * 未编译验证（仓库无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <cstdio>

#include <QtCore/QCoreApplication>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>
#include <QtCore/QTextStream>

#include <Axon/Client.h>
#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/Request.h>
#include <Axon/Session.h>
#include <Axon/Tool.h>
#include <Axon/Types.h>

#include "ExampleConfig.h"

namespace {

/// 缺省配置文件（相对当前工作目录）
const char *const kDefaultConfigPath = "config.example.json";

/// 缺省提问：引导模型调用 os_info（模型不一定照做，示例仍会打印最终文本）
const char *const kDefaultPrompt = "用 os_info 看系统信息";

/// 内置工具名（与配置/注册表同一口径）
const char *const kToolNameOsInfo = "os_info";

// ------------------------------ 退出码语义 ------------------------------
const int kExitOk = 0;            ///< 正常结束（收到 finished）
const int kExitSetup = 1;         ///< 配置/Client/Session/工具注册失败
const int kExitRequestFailed = 2; ///< 请求失败（failed，error 已打印）
const int kExitCancelled = 3;     ///< 请求被取消
const int kExitLoopError = 4;     ///< 事件循环提前退出且未收到任何终态

/// 把中文错误写到 stderr 并立即刷新（示例不做日志框架）
void printError(QTextStream &err, const QString &module, const QString &message)
{
    err << "[" << module << "] " << message << endl;
    err.flush();
    std::fflush(stderr);
}

/**
 * @brief 自定义工具示例：把参数 `text` 原样回显给模型。
 *
 * 线程：`execute()` 由库在工具线程调用；不得操作 UI/QObject，也不得抛异常出界。
 * 生命周期：工具对象归宿主（本示例为栈对象），必须活过所有在途调用。
 */
class EchoTool : public axon::Tool
{
public:
    /// @copydoc axon::Tool::name()
    QString name() const override
    {
        return QString("echo_tool");
    }

    /// @copydoc axon::Tool::description()
    QString description() const override
    {
        return QString("回显一段文本（宿主自定义工具示例）；需要原样返回一段文本时使用");
    }

    /// @copydoc axon::Tool::parametersSchema()
    QJsonObject parametersSchema() const override
    {
        QJsonObject textProperty;
        textProperty.insert(QString("type"), QString("string"));
        textProperty.insert(QString("description"), QString("要回显的文本"));

        QJsonObject pathProperty;
        pathProperty.insert(QString("type"), QString("string"));
        pathProperty.insert(QString("description"), QString("可选：调用方附带的路径上下文，仅原样回显"));

        QJsonObject properties;
        properties.insert(QString("text"), textProperty);
        properties.insert(QString("path"), pathProperty);

        QJsonArray required;
        required.append(QString("text"));

        QJsonObject schema;
        schema.insert(QString("type"), QString("object"));
        schema.insert(QString("properties"), properties);
        schema.insert(QString("required"), required);
        return schema;
    }

    /// @copydoc axon::Tool::execute(const QJsonObject &, ToolContext &, ToolResult *, Error *)
    bool execute(const QJsonObject &arguments, axon::ToolContext &context,
                 axon::ToolResult *result, axon::Error *error) override
    {
        // context 只读（取消标志/围栏根）；本示例不阻塞，因此无需轮询 isCancellationRequested()
        Q_UNUSED(context);

        const QString text = arguments.value(QString("text")).toString();
        if (true == text.isEmpty())
        {
            if (nullptr != error)
            {
                *error = axon::Error();
                error->code = axon::ErrorCode::ToolInvalidArguments;
                error->message = QString("参数 text 不能为空");
            }
            return false;
        }

        if (nullptr != result)
        {
            result->text = QString("echo: ") + text;
            result->meta.insert(QString("chars"), text.size());
        }
        return true;
    }
};

/**
 * @brief 控制台确认处理器示例：打印待确认调用并自动允许。
 *
 * 线程：只在 Client 线程被调用（库契约）；真实宿主应弹窗或异步询问，再调用
 *       reply->complete(true/false)，不得阻塞事件循环、不得 delete reply。
 * 生命周期：handler 归宿主所有，必须长于 Client（本示例为栈对象，先于 Client 声明）。
 */
class ConsoleApprovalHandler : public axon::ToolApprovalHandler
{
public:
    /**
     * @brief 构造。
     * @param[in] pOut 控制台输出流（非拥有；必须活过 handler）
     */
    explicit ConsoleApprovalHandler(QTextStream *pOut)
        : m_pOut(pOut)
    {
    }

    /// @copydoc axon::ToolApprovalHandler::requestApproval(const ToolCallInfo &, ToolApprovalReply *)
    void requestApproval(const axon::ToolCallInfo &call, axon::ToolApprovalReply *reply) override
    {
        if (nullptr != m_pOut)
        {
            *m_pOut << "[approval] tool=" << call.toolName << " callId=" << call.callId << endl;
            *m_pOut << "[approval] reason=" << call.reason << endl;
            *m_pOut << "[approval] arguments="
                    << QString::fromUtf8(QJsonDocument(call.arguments).toJson(QJsonDocument::Compact))
                    << endl;
            *m_pOut << "[approval] 控制台示例自动允许（真实宿主必须询问用户；拒绝传 false）" << endl;
            m_pOut->flush();
            std::fflush(stdout);
        }

        // 库只借用 reply 指针：本次回调返回后仍可用它异步应答，但不得保存/删除
        if (nullptr != reply)
        {
            reply->complete(true);
        }
    }

private:
    QTextStream *m_pOut = nullptr;  ///< 控制台输出（非拥有）
};

} // namespace

/**
 * @brief Tool 示例入口。
 * @param[in] argc 参数个数
 * @param[in] argv argv[1]=配置文件路径（可选）、argv[2]=提问（可选）
 * @return 见 kExitOk～kExitLoopError 的退出码语义
 */
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    QTextStream out(stdout);
    out.setCodec("UTF-8");
    QTextStream err(stderr);
    err.setCodec("UTF-8");

    // ---------------- 1) 参数与配置（example 负责 I/O，库不读文件/环境变量） ----------------
    QString configPath = QString::fromLocal8Bit(kDefaultConfigPath);
    if (argc > 1)
    {
        configPath = QString::fromLocal8Bit(argv[1]);
    }
    QString prompt = QString::fromLocal8Bit(kDefaultPrompt);
    if (argc > 2)
    {
        prompt = QString::fromLocal8Bit(argv[2]);
    }

    axon::Config config;
    QString configError;
    if (false == loadExampleConfig(configPath, &config, &configError))
    {
        printError(err, QString("example.tool"), QString("读取配置失败：") + configError);
        return kExitSetup;
    }
    applyEnvironmentOverrides(&config);

    // 内置工具只在配置 enabled=true 时才由组合根创建并注册（03 §2.3、AGENTS.md §9.6）；
    // 这里显式打开 os_info，随后再用公开 API setToolEnabled() 演示运行期启用。
    config.tools.osInfo.enabled = true;

    // ---------------- 2) 宿主对象先于 Client 声明：handler/tool 必须活过 Client 与在途调用 ----------------
    ConsoleApprovalHandler approvalHandler(&out);
    EchoTool echoTool;

    axon::Error createError;
    QScopedPointer<axon::Client> client(axon::Client::create(config, nullptr, &createError));
    if (true == client.isNull())
    {
        printError(err, QString("example.tool"),
                   QString("创建 Client 失败：") + createError.toString());
        return kExitSetup;
    }

    // ---------------- 3) 注册/启用工具与确认通道（全部走公开 API） ----------------
    axon::Error toolError;
    if (false == client->registerTool(&echoTool, &toolError))
    {
        printError(err, QString("example.tool"),
                   QString("注册 echo_tool 失败：") + toolError.toString());
        return kExitSetup;
    }
    if (false == client->setToolEnabled(echoTool.name(), true))
    {
        printError(err, QString("example.tool"), QString("启用 echo_tool 失败（工具未注册）"));
        return kExitSetup;
    }
    if (false == client->setToolEnabled(QString(kToolNameOsInfo), true))
    {
        printError(err, QString("example.tool"),
                   QString("启用 os_info 失败（检查 config.tools.osInfo.enabled）"));
        return kExitSetup;
    }
    client->setToolApprovalHandler(&approvalHandler);

    // 打印当前可用工具（与请求 tools 字段同一口径：注册 ∧ 启用 ∧ 未被过滤）
    const QList<axon::ToolSpec> availableTools = client->availableTools();
    out << "[example.tool] 可用工具：";
    for (int index = 0; index < availableTools.size(); ++index)
    {
        if (0 != index)
        {
            out << ", ";
        }
        out << availableTools.at(index).name;
    }
    out << endl;
    out.flush();

    axon::Session *session = client->createSession();
    if (nullptr == session)
    {
        printError(err, QString("example.tool"), QString("创建会话失败（Client 正在关闭或线程误用）"));
        return kExitSetup;
    }

    // ---------------- 4) 发起请求；send() 后立即 connect（R-6 队列投递不丢 started） ----------------
    axon::Request *request = session->send(prompt);
    if (nullptr == request)
    {
        printError(err, QString("example.tool"), QString("send() 返回空（空文本/Client 关闭/线程误用）"));
        return kExitSetup;
    }

    int exitCode = kExitLoopError;  ///< 事件循环退出后的最终退出码（终态槽内改写）

    QObject::connect(request, &axon::Request::started, &app, [&out]()
    {
        out << "[started] 请求已开始（经事件队列投递）" << endl;
        out.flush();
    });

    QObject::connect(request, &axon::Request::toolCallStarted, &app,
                     [&out](const QString &callId, const QString &toolName)
    {
        out << "[toolCallStarted] callId=" << callId << " tool=" << toolName << endl;
        out.flush();
    });

    QObject::connect(request, &axon::Request::toolCallFinished, &app,
                     [&out](const QString &callId, const axon::ToolResult &result,
                            const axon::Error &error)
    {
        if (true == error.isError())
        {
            out << "[toolCallFinished] callId=" << callId
                << " 失败：" << error.toString() << endl;
        }
        else
        {
            out << "[toolCallFinished] callId=" << callId << " 结果：" << result.text << endl;
        }
        out.flush();
    });

    QObject::connect(request, &axon::Request::toolApprovalRequested, &app,
                     [&out](const axon::ToolCallInfo &info)
    {
        // 展示信号；真正的应答走 ToolApprovalHandler（见 ConsoleApprovalHandler）
        out << "[toolApprovalRequested] callId=" << info.callId
            << " tool=" << info.toolName << " reason=" << info.reason << endl;
        out.flush();
    });

    QObject::connect(request, &axon::Request::finished, &app,
                     [&out, &exitCode, &app](const axon::Response &response)
    {
        out << endl;
        out << "[finished] 最终文本：" << response.message.content << endl;
        out << "[finished] toolRounds=" << response.toolRounds
            << " totalTokens=" << response.usage.totalTokens << endl;
        out.flush();
        exitCode = kExitOk;
        app.quit();
    });

    QObject::connect(request, &axon::Request::failed, &app,
                     [&err, &exitCode, &app](const axon::Error &error)
    {
        printError(err, QString("example.tool"), QString("请求失败：") + error.toString());
        exitCode = kExitRequestFailed;
        app.quit();
    });

    QObject::connect(request, &axon::Request::cancelled, &app, [&out, &exitCode, &app]()
    {
        out << endl << "[cancelled] 请求已取消（未得到完整回复）" << endl;
        out.flush();
        exitCode = kExitCancelled;
        app.quit();
    });

    // ---------------- 5) 事件循环收尾（终态后 quit）；Client 最后析构 ----------------
    const int loopCode = app.exec();
    out.flush();
    std::fflush(stdout);
    if (0 != loopCode)
    {
        printError(err, QString("example.tool"),
                   QString("事件循环异常退出：%1").arg(loopCode));
        return (kExitOk == exitCode) ? kExitLoopError : exitCode;
    }
    // client 在此作用域末尾析构；approvalHandler/echoTool 先于 Client 声明，活到最后
    return exitCode;
}
