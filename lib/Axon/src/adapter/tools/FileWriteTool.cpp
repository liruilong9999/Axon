/**
 * @file   FileWriteTool.cpp
 * @brief  内置工具 `file_write` 的实现（围栏校验 + 覆盖保护 + 大小上限 + QSaveFile 原子写）。
 *
 * 设计依据：03 分册 §2.1、§5.2、§5.3、§8.3 的 T-10/T-12/T-13/T-14/T-35/T-36。
 *
 * 执行顺序：
 * 1. 出参判空与参数校验（`path`/`content` 都必须是字符串）；
 * 2. 内容大小上限（超限直接拒绝，不创建文件，T-12）；
 * 3. `PathGuard` 可用性与写场景解析（符号链接目标/越界/Windows 危险路径段）；
 * 4. 覆盖保护（默认不覆盖，T-13）与父目录策略（T-35）；
 * 5. `QSaveFile` 原子写（失败时原文件保持原内容，T-14）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "FileWriteTool.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonValue>
#include <QtCore/QSaveFile>

#include <Axon/Error.h>

#include "PathGuard.h"
#include "internal/AxonLog.h"

namespace axon {

namespace {

/// 写上限的合法下限（与 ToolsConfig::FileWrite::maxBytes 的配置校验口径一致）
const int kMinWriteBytes = 1024;

/// 写上限的合法上限（03 分册 §5.3 的硬上限 8 MiB）
const int kMaxWriteBytes = 8 * 1024 * 1024;

/**
 * @brief 统一的失败收口：填 Error 并返回 false。
 * @param[out] error   错误出参
 * @param[in]  code    错误码
 * @param[in]  message 中文短句（不含绝对路径）
 * @param[in]  detail  诊断细节（只进日志，不回填模型），可为空
 * @return 恒为 false
 */
bool failWrite(Error *error, ErrorCode code, const QString &message,
               const QString &detail = QString())
{
    *error = Error();
    error->code = code;
    error->message = message;
    error->detail = detail;
    return false;
}

} // namespace

FileWriteTool::FileWriteTool(const ToolsConfig::FileWrite &config, const QString &workspaceRoot)
    : m_config(config)
    , m_workspaceRoot(workspaceRoot)
{
}

QString FileWriteTool::name() const
{
    return QString("file_write");
}

QString FileWriteTool::description() const
{
    return QString("把 UTF-8 文本写入工作目录内的文件（原子写）；默认不覆盖已存在文件，"
                   "只能写工作目录围栏内的相对路径");
}

QJsonObject FileWriteTool::parametersSchema() const
{
    QJsonObject pathProperty;
    pathProperty.insert(QString("type"), QString("string"));
    pathProperty.insert(QString("description"), QString("相对工作目录的文件路径，禁止越界"));

    QJsonObject contentProperty;
    contentProperty.insert(QString("type"), QString("string"));
    contentProperty.insert(QString("description"), QString("要写入的 UTF-8 文本内容"));
    contentProperty.insert(QString("maxLength"), m_config.maxBytes);

    QJsonObject properties;
    properties.insert(QString("path"), pathProperty);
    properties.insert(QString("content"), contentProperty);

    QJsonArray required;
    required.append(QString("path"));
    required.append(QString("content"));

    QJsonObject schema;
    schema.insert(QString("type"), QString("object"));
    schema.insert(QString("properties"), properties);
    schema.insert(QString("required"), required);
    schema.insert(QString("additionalProperties"), false);
    return schema;
}

int FileWriteTool::effectiveMaxBytes() const
{
    int limit = m_config.maxBytes;
    // 配置理论上已校验；这里按硬上限钳制，避免手改值对象绕过校验
    if (limit < kMinWriteBytes)
    {
        limit = kMinWriteBytes;
    }
    if (limit > kMaxWriteBytes)
    {
        limit = kMaxWriteBytes;
    }
    return limit;
}

bool FileWriteTool::execute(const QJsonObject &arguments, ToolContext &context,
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

    // ---------- 1) 参数校验 ----------
    const QJsonValue pathValue = arguments.value(QString("path"));
    if (false == pathValue.isString())
    {
        return failWrite(error, ErrorCode::ToolInvalidArguments,
                         QString("参数 path 缺失或不是字符串"));
    }
    const QString inputPath = pathValue.toString();
    if (true == inputPath.isEmpty())
    {
        return failWrite(error, ErrorCode::ToolInvalidArguments, QString("参数 path 不能为空"));
    }

    const QJsonValue contentValue = arguments.value(QString("content"));
    if (false == contentValue.isString())
    {
        return failWrite(error, ErrorCode::ToolInvalidArguments,
                         QString("参数 content 缺失或不是字符串"));
    }
    // 统一按 UTF-8 写入，不转换换行、不加 BOM（03 §5.3）
    const QByteArray bytes = contentValue.toString().toUtf8();

    // ---------- 2) 大小上限（超限不创建文件，T-12） ----------
    const int limit = effectiveMaxBytes();
    if (bytes.size() > limit)
    {
        return failWrite(error, ErrorCode::ToolFileTooLarge,
                         QString("写入内容超过上限（%1 字节 > %2 字节）").arg(bytes.size()).arg(limit));
    }

    internal::AxonLog log(LogLevel::Info);

    // ---------- 3) 围栏可用性与写场景路径解析 ----------
    const PathGuard guard(m_workspaceRoot);
    if (false == guard.isUsable())
    {
        log.warning(QString("axon.tool"), QString("file_write 拒绝执行：工作目录围栏不可用"));
        return failWrite(error, ErrorCode::ToolPathInvalid,
                         QString("工作目录围栏未配置或不可用，file_write 不可用"));
    }

    QString canonicalPath;
    if (false == guard.resolve(inputPath, true, &canonicalPath, error))
    {
        log.warning(QString("axon.tool"), QString("file_write 路径校验失败"));
        return false;
    }

    // ---------- 4) 取消检查点（进入 IO 前） ----------
    if (true == context.isCancellationRequested())
    {
        return failWrite(error, ErrorCode::ToolCancelled, QString("工具执行已取消"));
    }

    // ---------- 5) 覆盖保护与父目录策略 ----------
    const QFileInfo targetInfo(canonicalPath);
    const bool existed = targetInfo.exists();
    if (true == existed)
    {
        if (true == targetInfo.isDir())
        {
            return failWrite(error, ErrorCode::ToolIoError, QString("目标是目录，不能写入"));
        }
        if (false == m_config.allowOverwrite)
        {
            return failWrite(error, ErrorCode::ToolFileExists,
                             QString("目标文件已存在且未允许覆盖"));
        }
    }

    const QString parentDir = targetInfo.absolutePath();
    if (false == QDir(parentDir).exists())
    {
        if (false == m_config.createParentDirs)
        {
            // T-35：缺父目录且未开启自动创建 → ToolIoError（不创建任何目录）
            return failWrite(error, ErrorCode::ToolIoError,
                             QString("目标文件的父目录不存在，且未允许自动创建"));
        }
        if (false == QDir().mkpath(parentDir))
        {
            return failWrite(error, ErrorCode::ToolIoError, QString("创建父目录失败"));
        }
    }

    // ---------- 6) 原子写（QSaveFile：失败时原文件保持原内容，T-14） ----------
    QSaveFile file(canonicalPath);
    if (false == file.open(QIODevice::WriteOnly))
    {
        return failWrite(error, ErrorCode::ToolIoError, QString("打开目标文件进行写入失败"),
                         file.errorString());
    }

    const qint64 written = file.write(bytes);
    if ((written < 0) || (written != static_cast<qint64>(bytes.size())))
    {
        const QString detail = file.errorString();
        // 取消临时文件，避免留下半成品（QSaveFile 的兄弟 API）
        file.cancelWriting();
        return failWrite(error, ErrorCode::ToolIoError, QString("写入文件失败"), detail);
    }

    if (false == file.commit())
    {
        return failWrite(error, ErrorCode::ToolIoError, QString("提交写入失败（原子替换未能完成）"),
                         file.errorString());
    }

    result->text = QString("已写入 %1 字节（%2）")
                       .arg(bytes.size())
                       .arg(existed ? QString("覆盖已有文件") : QString("新建文件"));
    result->meta.insert(QString("bytes"), bytes.size());
    result->meta.insert(QString("created"), false == existed);

    log.debug(QString("axon.tool"),
              QString("file_write 完成：%1 字节，新建=%2")
                  .arg(bytes.size())
                  .arg(existed ? QString("否") : QString("是")));
    return true;
}

} // namespace axon
