/**
 * @file   OsInfoTool.cpp
 * @brief  内置工具 `os_info` 的实现（QSysInfo 只读查询，无 I/O、无进程）。
 *
 * 设计依据：03 分册 §2.1、§8.3 的 T-33；`lib/Tests/tst_approval.cpp` T-33。
 *
 * 返回文本（供模型理解宿主环境）：操作系统名 / 版本 / 架构 / 路径分隔符 / 临时目录，
 * `includeHostName=true` 时追加主机名。meta 固定给 `os` / `version` / `arch`，
 * 主机名默认**不出现**在 meta 里（可识别信息，03 §2.1）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "OsInfoTool.h"

#include <QtCore/QDir>
#include <QtCore/QJsonArray>
#include <QtCore/QSysInfo>

#include <Axon/Error.h>

namespace axon {

namespace {

/// 无法识别平台时的占位值（保证 meta 字段非空，模型不会拿到空字符串）
const char *const kUnknownValue = "unknown";

/**
 * @brief 取操作系统的可读名称。
 * @return 优先 `prettyProductName()`；为空时退回内核类型
 */
QString osName()
{
    QString name = QSysInfo::prettyProductName();
    if (true == name.isEmpty())
    {
        name = QSysInfo::kernelType();
    }
    if (true == name.isEmpty())
    {
        name = QString::fromLatin1(kUnknownValue);
    }
    return name;
}

/**
 * @brief 取操作系统版本号。
 * @return 优先 `productVersion()`；为空时退回内核版本
 */
QString osVersion()
{
    QString version = QSysInfo::productVersion();
    if (true == version.isEmpty())
    {
        version = QSysInfo::kernelVersion();
    }
    if (true == version.isEmpty())
    {
        version = QString::fromLatin1(kUnknownValue);
    }
    return version;
}

/**
 * @brief 取 CPU 架构。
 * @return 优先 `currentCpuArchitecture()`；为空时退回编译期架构
 */
QString osArchitecture()
{
    QString arch = QSysInfo::currentCpuArchitecture();
    if (true == arch.isEmpty())
    {
        arch = QSysInfo::buildCpuArchitecture();
    }
    if (true == arch.isEmpty())
    {
        arch = QString::fromLatin1(kUnknownValue);
    }
    return arch;
}

} // namespace

OsInfoTool::OsInfoTool(const ToolsConfig::OsInfo &config)
    : m_config(config)
{
}

QString OsInfoTool::name() const
{
    return QString("os_info");
}

QString OsInfoTool::description() const
{
    return QString("返回宿主操作系统的名称、版本与 CPU 架构；"
                   "需要判断平台差异（路径分隔符、命令别名）时使用");
}

QJsonObject OsInfoTool::parametersSchema() const
{
    // 无参工具也必须给出 properties（不能返回空对象，03 §3.5 第 5 条）
    QJsonObject schema;
    schema.insert(QString("type"), QString("object"));
    schema.insert(QString("properties"), QJsonObject());
    schema.insert(QString("required"), QJsonArray());
    return schema;
}

bool OsInfoTool::execute(const QJsonObject &arguments, ToolContext &context,
                         ToolResult *result, Error *error)
{
    Q_UNUSED(arguments);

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

    // 取消检查点：本工具极快，只在入口检查一次（03 §7.2 的协作式取消约定）
    if (true == context.isCancellationRequested())
    {
        error->code = ErrorCode::ToolCancelled;
        error->message = QString("工具执行已取消");
        return false;
    }

    const QString os = osName();
    const QString version = osVersion();
    const QString arch = osArchitecture();

    // 结构化字段：os/version/arch 是 T-33 的硬契约；hostName 只在显式开启时出现
    result->meta.insert(QString("os"), os);
    result->meta.insert(QString("version"), version);
    result->meta.insert(QString("arch"), arch);

    QString text = QString("操作系统：%1\n版本：%2\n架构：%3\n路径分隔符：%4\n临时目录：%5")
                       .arg(os)
                       .arg(version)
                       .arg(arch)
                       .arg(QString(QDir::separator()))
                       .arg(QDir::tempPath());

    if (true == m_config.includeHostName)
    {
        const QString hostName = QSysInfo::machineHostName();
        result->meta.insert(QString("hostName"), hostName);
        text += QString("\n主机名：%1").arg(hostName);
    }

    result->text = text;
    return true;
}

} // namespace axon
