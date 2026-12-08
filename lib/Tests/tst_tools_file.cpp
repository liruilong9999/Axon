/**
 * @file   tst_tools_file.cpp
 * @brief  file_read / file_write 与工作目录围栏（PathGuard）的契约测试（阶段 3，测试先行）。
 *
 * 设计依据：03 分册 §8（测试策略）、§5.7（日志脱敏）、主文档 §10.2（工具用例 T-01～T-32）、
 *           AGENTS.md §9。
 *
 * 覆盖（用例名 ↔ 设计编号）：
 * | 编号 | 用例 |
 * | --- | --- |
 * | T-07 | fenceRejectsParentTraversal、readToolRejectsTraversal |
 * | T-08 | fenceRejectsAbsoluteOutside |
 * | T-09 | fenceRejectsSymlinkEscape |
 * | T-10 | writeRejectsSymlinkTarget |
 * | T-11 | readTruncatesAtLimit |
 * | T-12 | writeRejectsOversizeContent |
 * | T-13 | writeRefusesOverwriteByDefault |
 * | T-14 | writeKeepsOriginalOnFailure |
 * | T-15 | readRejectsInvalidUtf8 |
 * | T-16 | readStripsUtf8Bom |
 * | T-01 前提 | emptyFenceMakesToolsUnavailable（空围栏 → ToolPathInvalid） |
 * | T-26 | logRedaction_noSecretOrAbsolutePath |
 * | T-35 | writeCreatesParentDirsOnlyWhenEnabled（缺父目录 → ToolIoError；开启后成功） |
 *
 * 约束（03 §8.1）：
 * - 只用 QTemporaryDir 建独立围栏，绝不触碰真实用户目录；
 * - 不联网、不 sleep、不依赖管理员权限；
 * - 平台受限用例 QSKIP 并打印原因，不允许静默不跑。
 *
 * 本文件**未编译验证**（阶段 3 仓库无 Qt 套件，见 AGENTS.md §3.1）。
 *
 * 阶段 4 落地签名（测试先行契约；实现若调整，须同步本文件并在评审记录中说明）：
 * ```cpp
 * // src/adapter/tools/PathGuard.h
 * namespace axon {
 * class PathGuard
 * {
 * public:
 *     explicit PathGuard(const QString &workspaceRoot);
 *     bool isUsable() const;  // 围栏可用：非空、存在、是目录、canonical 非空
 *     // 解析并校验路径；成功时 canonicalPath 输出规范化绝对路径
 *     bool resolve(const QString &inputPath, bool forWrite,
 *                  QString *canonicalPath, Error *error) const;
 * };
 * }
 *
 * // src/adapter/tools/FileReadTool.h
 * namespace axon {
 * class FileReadTool : public Tool
 * {
 * public:
 *     FileReadTool(const ToolsConfig::FileRead &config, const QString &workspaceRoot);
 *     // 其余为 Tool 端口实现；参数：{"path": string}
 * };
 * }
 *
 * // src/adapter/tools/FileWriteTool.h
 * namespace axon {
 * class FileWriteTool : public Tool
 * {
 * public:
 *     FileWriteTool(const ToolsConfig::FileWrite &config, const QString &workspaceRoot);
 *     // 其余为 Tool 端口实现；参数：{"path": string, "content": string}
 * };
 * }
 * ```
 */
#include <QtCore/QCoreApplication>
#include <QtCore/QDebug>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonObject>
#include <QtCore/QScopedPointer>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>

#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/Tool.h>

// 阶段 4 落地：下列私有头在实现阶段创建；届时由 Tests/CMakeLists 统一 include 路径，
// 可改为 <adapter/tools/PathGuard.h> 等写法（当前用相对路径保证文件可定位）。
#include "../Axon/src/adapter/tools/FileReadTool.h"
#include "../Axon/src/adapter/tools/FileWriteTool.h"
#include "../Axon/src/adapter/tools/PathGuard.h"

namespace {

/// 构造只含 path 的参数对象（读工具）
QJsonObject makeReadArgs(const QString &path)
{
    QJsonObject args;
    args.insert(QString("path"), path);
    return args;
}

/// 构造含 path + content 的参数对象（写工具）
QJsonObject makeWriteArgs(const QString &path, const QString &content)
{
    QJsonObject args;
    args.insert(QString("path"), path);
    args.insert(QString("content"), content);
    return args;
}

/// 日志捕获目标（T-26 用；仅在一个用例内安装，测试单线程使用）
QStringList *g_pCapturedMessages = nullptr;

/**
 * @brief 临时消息处理器：把库日志收集到 g_pCapturedMessages。
 * @param[in] type    消息级别（未使用）
 * @param[in] context 日志上下文（未使用；不打印以免引入绝对路径）
 * @param[in] message 消息正文
 */
void captureLogMessage(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    Q_UNUSED(type);
    Q_UNUSED(context);
    if (nullptr != g_pCapturedMessages)
    {
        g_pCapturedMessages->append(message);
    }
}

} // namespace

/**
 * @brief 文件工具契约测试类。
 */
class TstToolsFile : public QObject
{
    Q_OBJECT

private slots:
    /// 建临时围栏目录
    void init();

    /// 清理临时目录与权限
    void cleanup();

    /// T-07：相对路径向上穿越被拒绝
    void fenceRejectsParentTraversal();

    /// T-08：围栏外的绝对路径被拒绝
    void fenceRejectsAbsoluteOutside();

    /// T-09：围栏内符号链接指向围栏外 → 解析后越界（Windows 无特权，QSKIP）
    void fenceRejectsSymlinkEscape();

    /// T-01 前提：空围栏不可用 → 工具一律 ToolPathInvalid（fail-closed）
    void emptyFenceMakesToolsUnavailable();

    /// 工具层（非 PathGuard）同样拒绝越界路径
    void readToolRejectsTraversal();

    /// T-11：超过 maxBytes 时截断并置 meta.truncated=true
    void readTruncatesAtLimit();

    /// T-15：非 UTF-8 字节 → ToolEncodingUnsupported，不猜 GBK
    void readRejectsInvalidUtf8();

    /// T-16：UTF-8 BOM 不进入结果文本
    void readStripsUtf8Bom();

    /// T-13：目标存在且 allowOverwrite=false → ToolFileExists，原内容不变
    void writeRefusesOverwriteByDefault();

    /// T-12：内容超过写上限 → ToolFileTooLarge，目标不创建
    void writeRejectsOversizeContent();

    /// 父目录不存在：createParentDirs=false 失败；true 成功
    void writeCreatesParentDirsOnlyWhenEnabled();

    /// T-10：写符号链接目标 → ToolPathInvalid（Windows 无特权，QSKIP）
    void writeRejectsSymlinkTarget();

    /// T-14：写入失败时原文件保持原内容（QSaveFile 原子性；Windows/root 下 QSKIP）
    void writeKeepsOriginalOnFailure();

    /// T-26：日志脱敏——debug 级下日志不出现密钥、围栏绝对路径与文件内容
    void logRedaction_noSecretOrAbsolutePath();

private:
    /// 围栏根目录
    QString fenceRoot() const;

    /// 围栏内相对路径的绝对路径
    QString absolutePath(const QString &relativePath) const;

    /// 创建父目录并写入字节（测试自身的准备动作）
    bool writeBytes(const QString &relativePath, const QByteArray &bytes) const;

    /// 读取文件全部字节
    QByteArray readBytes(const QString &relativePath) const;

private:
    QScopedPointer<QTemporaryDir> m_pTempDir;  ///< 每个用例独立的临时围栏
};

void TstToolsFile::init()
{
    m_pTempDir.reset(new QTemporaryDir());
    QVERIFY2(m_pTempDir->isValid(), "无法创建 QTemporaryDir，测试无法隔离");
}

void TstToolsFile::cleanup()
{
    // 恢复权限，避免只读目录影响临时目录删除
    if ((false == m_pTempDir.isNull()) && (true == m_pTempDir->isValid()))
    {
        QFile::setPermissions(m_pTempDir->path(),
                              QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                  | QFileDevice::ExeOwner);
    }
    m_pTempDir.reset();
}

QString TstToolsFile::fenceRoot() const
{
    return QDir(m_pTempDir->path()).absolutePath();
}

QString TstToolsFile::absolutePath(const QString &relativePath) const
{
    return QDir(fenceRoot()).absoluteFilePath(relativePath);
}

bool TstToolsFile::writeBytes(const QString &relativePath, const QByteArray &bytes) const
{
    const QString filePath = absolutePath(relativePath);
    QDir().mkpath(QFileInfo(filePath).absolutePath());

    QFile file(filePath);
    if (false == file.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        return false;
    }
    return bytes.size() == file.write(bytes);
}

QByteArray TstToolsFile::readBytes(const QString &relativePath) const
{
    QFile file(absolutePath(relativePath));
    if (false == file.open(QIODevice::ReadOnly))
    {
        return QByteArray();
    }
    return file.readAll();
}

void TstToolsFile::fenceRejectsParentTraversal()
{
    axon::PathGuard guard(fenceRoot());
    QVERIFY(true == guard.isUsable());

    QString canonicalPath;
    axon::Error error;
    QCOMPARE(false, guard.resolve(QString("../escape.txt"), false, &canonicalPath, &error));
    QCOMPARE(axon::ErrorCode::ToolPathOutsideWorkspace, error.code);
    QVERIFY(true == canonicalPath.isEmpty());
}

void TstToolsFile::fenceRejectsAbsoluteOutside()
{
    axon::PathGuard guard(fenceRoot());
    QVERIFY(true == guard.isUsable());

    // 根目录下的绝对路径必然在围栏外（不要求存在，先判越界）
    const QString outside = QDir::rootPath() + QString("axon_outside_test.txt");
    QString canonicalPath;
    axon::Error error;
    QCOMPARE(false, guard.resolve(outside, false, &canonicalPath, &error));
    QCOMPARE(axon::ErrorCode::ToolPathOutsideWorkspace, error.code);
}

void TstToolsFile::fenceRejectsSymlinkEscape()
{
#ifdef Q_OS_WIN
    QSKIP("Windows 创建符号链接需要 SeCreateSymbolicLinkPrivilege；QFile::link 只会生成 .lnk 快捷方式，"
          "本用例在 Windows 跳过");
#else
    const QString outsideFile = QDir::tempPath() + QString("/axon_symlink_target_%1.txt")
                                                       .arg(QCoreApplication::applicationPid());
    QFile outside(outsideFile);
    QVERIFY(true == outside.open(QIODevice::WriteOnly | QIODevice::Truncate));
    outside.write("outside");
    outside.close();

    const QString linkPath = absolutePath(QString("escape_link.txt"));
    QVERIFY(true == QFile::link(outsideFile, linkPath));

    axon::PathGuard guard(fenceRoot());
    QString canonicalPath;
    axon::Error error;
    QCOMPARE(false, guard.resolve(QString("escape_link.txt"), false, &canonicalPath, &error));
    QCOMPARE(axon::ErrorCode::ToolPathOutsideWorkspace, error.code);

    QFile::remove(linkPath);
    QFile::remove(outsideFile);
#endif
}

void TstToolsFile::emptyFenceMakesToolsUnavailable()
{
    axon::PathGuard guard(QString());
    QCOMPARE(false, guard.isUsable());

    axon::ToolsConfig::FileRead readConfig;
    readConfig.enabled = true;
    axon::FileReadTool readTool(readConfig, QString());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(false, readTool.execute(makeReadArgs(QString("a.txt")), context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolPathInvalid, error.code);

    axon::ToolsConfig::FileWrite writeConfig;
    writeConfig.enabled = true;
    axon::FileWriteTool writeTool(writeConfig, QString());

    axon::Error writeError;
    QCOMPARE(false, writeTool.execute(makeWriteArgs(QString("a.txt"), QString("x")),
                                      context, &result, &writeError));
    QCOMPARE(axon::ErrorCode::ToolPathInvalid, writeError.code);
}

void TstToolsFile::readToolRejectsTraversal()
{
    QVERIFY(true == writeBytes(QString("inside.txt"), QByteArray("inside")));

    axon::ToolsConfig::FileRead config;
    axon::FileReadTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(false, tool.execute(makeReadArgs(QString("../outside.txt")), context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolPathOutsideWorkspace, error.code);
}

void TstToolsFile::readTruncatesAtLimit()
{
    const int limit = 64 * 1024;  // 测试用小上限，仍在 1024～4194304 合法范围内
    QVERIFY(true == writeBytes(QString("big.txt"), QByteArray(200 * 1024, 'a')));

    axon::ToolsConfig::FileRead config;
    config.maxBytes = limit;
    axon::FileReadTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(true, tool.execute(makeReadArgs(QString("big.txt")), context, &result, &error));
    QCOMPARE(axon::ErrorCode::NoError, error.code);
    QCOMPARE(true, result.meta.value(QString("truncated")).toBool());
    // 截断后：正文不超过上限，且追加中文截断标记（留出标记余量）
    QVERIFY(result.text.size() <= limit + 64);
    QVERIFY(true == result.text.contains(QString("截断")));
}

void TstToolsFile::readRejectsInvalidUtf8()
{
    // GBK 的"你好"字节，不是合法 UTF-8
    QVERIFY(true == writeBytes(QString("gbk.txt"), QByteArray::fromHex("c4e3bac3")));

    axon::ToolsConfig::FileRead config;
    axon::FileReadTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(false, tool.execute(makeReadArgs(QString("gbk.txt")), context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolEncodingUnsupported, error.code);
}

void TstToolsFile::readStripsUtf8Bom()
{
    QByteArray withBom = QByteArray::fromHex("efbbbf");
    withBom.append("hello");
    QVERIFY(true == writeBytes(QString("bom.txt"), withBom));

    axon::ToolsConfig::FileRead config;
    axon::FileReadTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(true, tool.execute(makeReadArgs(QString("bom.txt")), context, &result, &error));
    QCOMPARE(QString("hello"), result.text);
    QVERIFY(false == result.text.startsWith(QChar(0xFEFF)));
}

void TstToolsFile::writeRefusesOverwriteByDefault()
{
    QVERIFY(true == writeBytes(QString("exists.txt"), QByteArray("old")));

    axon::ToolsConfig::FileWrite config;
    config.allowOverwrite = false;
    axon::FileWriteTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(false, tool.execute(makeWriteArgs(QString("exists.txt"), QString("new")),
                                 context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolFileExists, error.code);
    QCOMPARE(QByteArray("old"), readBytes(QString("exists.txt")));
}

void TstToolsFile::writeRejectsOversizeContent()
{
    axon::ToolsConfig::FileWrite config;
    config.maxBytes = 1024;
    axon::FileWriteTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    const QString big = QString(2000, QChar('x'));
    QCOMPARE(false, tool.execute(makeWriteArgs(QString("too_big.txt"), big), context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolFileTooLarge, error.code);
    QVERIFY(false == QFile::exists(absolutePath(QString("too_big.txt"))));
}

void TstToolsFile::writeCreatesParentDirsOnlyWhenEnabled()
{
    const QString nested = QString("sub/dir/a.txt");

    axon::ToolsConfig::FileWrite noDirs;
    noDirs.createParentDirs = false;
    axon::FileWriteTool toolNoDirs(noDirs, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(false, toolNoDirs.execute(makeWriteArgs(nested, QString("x")), context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolIoError, error.code);

    axon::ToolsConfig::FileWrite withDirs;
    withDirs.createParentDirs = true;
    axon::FileWriteTool toolWithDirs(withDirs, fenceRoot());

    axon::Error secondError;
    QCOMPARE(true, toolWithDirs.execute(makeWriteArgs(nested, QString("x")), context,
                                        &result, &secondError));
    QCOMPARE(axon::ErrorCode::NoError, secondError.code);
    QCOMPARE(QByteArray("x"), readBytes(nested));
}

void TstToolsFile::writeRejectsSymlinkTarget()
{
#ifdef Q_OS_WIN
    QSKIP("Windows 无符号链接创建特权；本用例仅验证 Unix 的符号链接目标拒绝");
#else
    QVERIFY(true == writeBytes(QString("real.txt"), QByteArray("real")));
    const QString linkPath = absolutePath(QString("link.txt"));
    QVERIFY(true == QFile::link(absolutePath(QString("real.txt")), linkPath));

    axon::ToolsConfig::FileWrite config;
    config.allowOverwrite = true;
    axon::FileWriteTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(false, tool.execute(makeWriteArgs(QString("link.txt"), QString("hijack")),
                                 context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolPathInvalid, error.code);
    QCOMPARE(QByteArray("real"), readBytes(QString("real.txt")));
#endif
}

void TstToolsFile::writeKeepsOriginalOnFailure()
{
#ifdef Q_OS_WIN
    QSKIP("Windows 的目录只读属性不阻止创建文件，无法可靠构造写入失败；本用例在 Windows 跳过");
#else
    QVERIFY(true == writeBytes(QString("atomic.txt"), QByteArray("keep")));

    // 去掉目录写权限，使 QSaveFile 无法创建临时文件
    const QFileDevice::Permissions writable = QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                              | QFileDevice::ExeOwner;
    QVERIFY(true == QFile::setPermissions(fenceRoot(), QFileDevice::ReadOwner
                                                          | QFileDevice::ExeOwner));
    if (true == QFileInfo(fenceRoot()).isWritable())
    {
        QFile::setPermissions(fenceRoot(), writable);
        QSKIP("目录仍可写（可能以 root 运行），无法构造写入失败场景");
    }

    axon::ToolsConfig::FileWrite config;
    config.allowOverwrite = true;
    axon::FileWriteTool tool(config, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    // 测试内直接构造：公开构造仅供库内部使用；阶段 4 若改为私有，可在工具头提供测试工厂
    axon::ToolContext context;
    QCOMPARE(false, tool.execute(makeWriteArgs(QString("atomic.txt"), QString("overwrite")),
                                 context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolIoError, error.code);

    QVERIFY(true == QFile::setPermissions(fenceRoot(), writable));
    QCOMPARE(QByteArray("keep"), readBytes(QString("atomic.txt")));
#endif
}

void TstToolsFile::logRedaction_noSecretOrAbsolutePath()
{
    // T-26（工具层可静态断言的部分）：03 §5.7 规定日志默认不记绝对路径、不记文件内容、不记密钥。
    // 完整 T-26 是"开 debug 跑 T-07/T-23"的 Client 级回归——需要库内 AxonLog 实现（阶段 4）
    // 与 debug 级别配置生效；本用例先锁住工具层"永不把这三类内容写进 Qt 日志"的硬约束，
    // Client 级回归留到阶段 5 的 Harness 离线验证（README §5 已注明分工）。
    const QString secret = QString("sk-axon-log-secret");
    QVERIFY(true == writeBytes(QString("secret.txt"), secret.toUtf8()));

    QStringList captured;
    g_pCapturedMessages = &captured;
    QtMessageHandler previousHandler = qInstallMessageHandler(captureLogMessage);

    axon::ToolsConfig::FileRead readConfig;
    readConfig.enabled = true;
    axon::FileReadTool readTool(readConfig, fenceRoot());

    axon::ToolResult result;
    axon::Error error;
    axon::ToolContext context;  // 测试内直接构造：公开构造仅供库内部使用（Tool.h）

    // 失败路径（T-07 越界）与成功路径（T-16 读文件）各走一遍，覆盖可能打日志的两种分支
    QCOMPARE(false, readTool.execute(makeReadArgs(QString("../outside.txt")), context, &result, &error));
    QCOMPARE(axon::ErrorCode::ToolPathOutsideWorkspace, error.code);

    axon::Error secondError;
    QCOMPARE(true, readTool.execute(makeReadArgs(QString("secret.txt")), context, &result, &secondError));

    qInstallMessageHandler(previousHandler);
    g_pCapturedMessages = nullptr;

    // "必须永不出现"类断言：即使实现完全不打日志也成立（契约要求是"不得出现"，不是"必须出现"）
    for (const QString &message : captured)
    {
        QVERIFY2(false == message.contains(secret),
                 "日志不得出现文件内容/密钥（03 §5.7）");
        QVERIFY2(false == message.contains(fenceRoot()),
                 "logAbsolutePaths=false 时日志不得出现围栏绝对路径（03 §5.7）");
    }
}

QTEST_GUILESS_MAIN(TstToolsFile)
#include "tst_tools_file.moc"
