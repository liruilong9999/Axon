/**
 * @file   FileReadTool.cpp
 * @brief  内置工具 `file_read` 的实现（围栏校验 + 有界读取 + UTF-8 校验 + 截断标记）。
 *
 * 设计依据：03 分册 §2.1、§5.2、§5.3、§7.2、§8.3 的 T-11/T-15/T-16/T-26/T-36。
 *
 * 执行顺序：
 * 1. 出参判空、参数校验（`path` 必填字符串，`maxBytes` 可选正整数）；
 * 2. `PathGuard` 可用性判定（空围栏 → ToolPathInvalid，T-36）；
 * 3. `PathGuard::resolve(..., forWrite=false)`（越界/符号链接逃逸 → 错误码透传）；
 * 4. 文件存在性/目录判定，按上限读取（上限内一次读完；超限读前 N 字节并标记截断）；
 * 5. 去掉 UTF-8 BOM，用 `QTextCodec` 的 `invalidChars` 判定非法 UTF-8（不猜 GBK）；
 * 6. 填 `ToolResult`（text + meta：bytes/size/truncated），失败分支只记相对路径。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "FileReadTool.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonValue>
#include <QtCore/QTextCodec>

#include <Axon/Error.h>

#include "PathGuard.h"
#include "internal/AxonLog.h"

namespace axon {

namespace {

/// 读上限的合法下限（与 ToolsConfig::FileRead::maxBytes 的配置校验口径一致）
const int kMinReadBytes = 1024;

/// 读上限的合法上限（03 分册 §5.3 的硬上限 4 MiB）
const int kMaxReadBytes = 4 * 1024 * 1024;

/// UTF-8 BOM 的三个字节
const unsigned char kUtf8Bom0 = 0xEF;
const unsigned char kUtf8Bom1 = 0xBB;
const unsigned char kUtf8Bom2 = 0xBF;

/**
 * @brief 去掉字节串开头的 UTF-8 BOM。
 * @param[in] data 原始字节
 * @return 去 BOM 后的字节（拷贝；无 BOM 时原样返回）
 */
QByteArray stripUtf8Bom(const QByteArray &data)
{
    if (data.size() < 3)
    {
        return data;
    }
    const unsigned char first = static_cast<unsigned char>(data.at(0));
    const unsigned char second = static_cast<unsigned char>(data.at(1));
    const unsigned char third = static_cast<unsigned char>(data.at(2));
    if ((kUtf8Bom0 == first) && (kUtf8Bom1 == second) && (kUtf8Bom2 == third))
    {
        return data.mid(3);
    }
    return data;
}

/**
 * @brief 截断可能落在多字节 UTF-8 字符中间时，砍掉末尾不完整的序列。
 *
 * 截断读取的边界可能把一个 2～4 字节字符切成两半；直接解码会得到"非法 UTF-8"的误判。
 * 这里从尾部向前最多看 3 个续字节，按首字节声明的长度判断末尾序列是否完整：
 * 不完整则整段砍掉，完整或首字节本身非法则原样返回（让解码器给出真实判定）。
 *
 * @param[in] data 截断后的字节串
 * @return 末尾序列完整时的原串，或砍掉不完整尾部的新串
 */
QByteArray trimIncompleteUtf8Tail(const QByteArray &data)
{
    int end = data.size();
    int index = end - 1;
    int continuationCount = 0;

    // 从尾部跳过最多 3 个续字节（10xxxxxx）
    while ((index >= 0) && (continuationCount < 3))
    {
        const unsigned char byte = static_cast<unsigned char>(data.at(index));
        if (0x80 == (byte & 0xC0))
        {
            --index;
            ++continuationCount;
            continue;
        }
        break;
    }
    if (index < 0)
    {
        // 整段都是续字节：交给解码器判非法，不做猜测
        return data;
    }

    const unsigned char lead = static_cast<unsigned char>(data.at(index));
    int needed = 0;
    if (0x80 > lead)
    {
        needed = 1;
    }
    else if (0xC0 == (lead & 0xE0))
    {
        // 110xxxxx：2 字节字符
        needed = 2;
    }
    else if (0xE0 == (lead & 0xF0))
    {
        // 1110xxxx：3 字节字符
        needed = 3;
    }
    else if (0xF0 == (lead & 0xF8))
    {
        // 11110xxx：4 字节字符
        needed = 4;
    }
    else
    {
        // 非法首字节：让解码器报非法，不在这里吞掉
        return data;
    }

    const int available = end - index;
    if (available < needed)
    {
        return data.left(index);
    }
    return data;
}

/**
 * @brief 按 UTF-8 严格解码。
 * @param[in]  data    字节串（已去 BOM、已修剪不完整尾部）
 * @param[out] pValid  是否全部为合法 UTF-8
 * @return 解码后的文本；非法字节被替换为 U+FFFD（调用方据 pValid 拒绝结果）
 */
QString decodeUtf8Strict(const QByteArray &data, bool *pValid)
{
    if (nullptr != pValid)
    {
        *pValid = true;
    }
    QTextCodec *pCodec = QTextCodec::codecForName("UTF-8");
    if (nullptr == pCodec)
    {
        if (nullptr != pValid)
        {
            *pValid = false;
        }
        return QString();
    }

    QTextCodec::ConverterState state;
    const QString text = pCodec->toUnicode(data.constData(), data.size(), &state);
    if (nullptr != pValid)
    {
        *pValid = (0 == state.invalidChars);
    }
    return text;
}

/**
 * @brief 统一的失败收口：填 Error 并返回 false。
 * @param[out] error   错误出参
 * @param[in]  code    错误码
 * @param[in]  message 中文短句（不含绝对路径）
 * @param[in]  detail  诊断细节（只进日志，不回填模型），可为空
 * @return 恒为 false
 */
bool failRead(Error *error, ErrorCode code, const QString &message, const QString &detail = QString())
{
    *error = Error();
    error->code = code;
    error->message = message;
    error->detail = detail;
    return false;
}

/**
 * @brief 计日志用的相对路径（只用于日志，不参与安全判定）。
 * @param[in] workspaceRoot 围栏根
 * @param[in] canonicalPath 已校验的 canonical 绝对路径
 * @return 相对围栏根的路径（统一 `/` 分隔）
 */
QString relativeForLog(const QString &workspaceRoot, const QString &canonicalPath)
{
    if (true == workspaceRoot.isEmpty())
    {
        return QString();
    }
    return QDir(workspaceRoot).relativeFilePath(canonicalPath);
}

} // namespace

FileReadTool::FileReadTool(const ToolsConfig::FileRead &config, const QString &workspaceRoot)
    : m_config(config)
    , m_workspaceRoot(workspaceRoot)
{
}

QString FileReadTool::name() const
{
    return QString("file_read");
}

QString FileReadTool::description() const
{
    return QString("读取工作目录内的 UTF-8 文本文件；超过大小上限会截断并注明；"
                   "只能读工作目录围栏内的相对路径");
}

QJsonObject FileReadTool::parametersSchema() const
{
    QJsonObject pathProperty;
    pathProperty.insert(QString("type"), QString("string"));
    pathProperty.insert(QString("description"), QString("相对工作目录的文件路径，禁止越界"));

    QJsonObject maxBytesProperty;
    maxBytesProperty.insert(QString("type"), QString("integer"));
    maxBytesProperty.insert(QString("description"), QString("本次读取的最大字节数，不得超过配置上限"));
    maxBytesProperty.insert(QString("minimum"), 1);
    maxBytesProperty.insert(QString("maximum"), m_config.maxBytes);

    QJsonObject properties;
    properties.insert(QString("path"), pathProperty);
    properties.insert(QString("maxBytes"), maxBytesProperty);

    QJsonArray required;
    required.append(QString("path"));

    QJsonObject schema;
    schema.insert(QString("type"), QString("object"));
    schema.insert(QString("properties"), properties);
    schema.insert(QString("required"), required);
    schema.insert(QString("additionalProperties"), false);
    return schema;
}

int FileReadTool::effectiveMaxBytes(const QJsonObject &arguments) const
{
    int limit = m_config.maxBytes;
    // 配置理论上已校验；这里按硬上限钳制，避免手改值对象绕过校验
    if (limit < kMinReadBytes)
    {
        limit = kMinReadBytes;
    }
    if (limit > kMaxReadBytes)
    {
        limit = kMaxReadBytes;
    }

    if (true == arguments.contains(QString("maxBytes")))
    {
        const QJsonValue value = arguments.value(QString("maxBytes"));
        if (true == value.isDouble())
        {
            const double requested = value.toDouble();
            if (requested >= 1.0)
            {
                const int requestedInt = static_cast<int>(requested);
                if (requestedInt < limit)
                {
                    limit = requestedInt;
                }
            }
        }
    }
    return limit;
}

bool FileReadTool::execute(const QJsonObject &arguments, ToolContext &context,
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

    // ---------- 1) 参数校验（执行前，不进文件操作） ----------
    const QJsonValue pathValue = arguments.value(QString("path"));
    if (false == pathValue.isString())
    {
        return failRead(error, ErrorCode::ToolInvalidArguments,
                        QString("参数 path 缺失或不是字符串"));
    }
    const QString inputPath = pathValue.toString();
    if (true == inputPath.isEmpty())
    {
        return failRead(error, ErrorCode::ToolInvalidArguments, QString("参数 path 不能为空"));
    }
    if ((true == arguments.contains(QString("maxBytes")))
        && (false == arguments.value(QString("maxBytes")).isDouble()))
    {
        return failRead(error, ErrorCode::ToolInvalidArguments,
                        QString("参数 maxBytes 必须是正整数"));
    }

    const int limit = effectiveMaxBytes(arguments);
    internal::AxonLog log(LogLevel::Info);

    // ---------- 2) 围栏可用性（空围栏 = 工具不可用，T-36） ----------
    const PathGuard guard(m_workspaceRoot);
    if (false == guard.isUsable())
    {
        log.warning(QString("axon.tool"), QString("file_read 拒绝执行：工作目录围栏不可用"));
        return failRead(error, ErrorCode::ToolPathInvalid,
                        QString("工作目录围栏未配置或不可用，file_read 不可用"));
    }

    // ---------- 3) 路径解析（越界/符号链接逃逸由 PathGuard 拦下） ----------
    QString canonicalPath;
    if (false == guard.resolve(inputPath, false, &canonicalPath, error))
    {
        log.warning(QString("axon.tool"),
                    QString("file_read 路径校验失败：%1").arg(inputPath.isEmpty()
                                                                   ? QString("空路径")
                                                                   : QString("已拒绝")));
        return false;
    }

    // ---------- 4) 取消检查点（进入 IO 前） ----------
    if (true == context.isCancellationRequested())
    {
        return failRead(error, ErrorCode::ToolCancelled, QString("工具执行已取消"));
    }

    // ---------- 5) 文件存在性与类型 ----------
    const QFileInfo fileInfo(canonicalPath);
    if (false == fileInfo.exists())
    {
        return failRead(error, ErrorCode::ToolFileNotFound, QString("目标文件不存在"));
    }
    if (true == fileInfo.isDir())
    {
        return failRead(error, ErrorCode::ToolIoError, QString("目标是目录，不是文本文件"));
    }

    QFile file(canonicalPath);
    if (false == file.open(QIODevice::ReadOnly))
    {
        return failRead(error, ErrorCode::ToolIoError, QString("打开文件失败"),
                        file.errorString());
    }

    // ---------- 6) 有界读取（超限：读前 N 字节 + 截断标记） ----------
    const qint64 fileSize = file.size();
    const bool truncated = (fileSize > static_cast<qint64>(limit));
    QByteArray data = truncated ? file.read(static_cast<qint64>(limit)) : file.readAll();
    const bool readFailed = (QFileDevice::NoError != file.error());
    const QString readErrorString = file.errorString();
    file.close();

    if (true == readFailed)
    {
        return failRead(error, ErrorCode::ToolIoError, QString("读取文件失败"), readErrorString);
    }

    // 取消检查点（IO 之后，长文件下最多延迟一次读取的耗时）
    if (true == context.isCancellationRequested())
    {
        return failRead(error, ErrorCode::ToolCancelled, QString("工具执行已取消"));
    }

    // ---------- 7) UTF-8 严格解码（截断边界可能切到多字节字符，先修剪） ----------
    if (true == truncated)
    {
        data = trimIncompleteUtf8Tail(data);
    }
    data = stripUtf8Bom(data);

    bool validUtf8 = false;
    QString text = decodeUtf8Strict(data, &validUtf8);
    if (false == validUtf8)
    {
        const QString relativePath = relativeForLog(m_workspaceRoot, canonicalPath);
        log.warning(QString("axon.tool"),
                    QString("file_read 拒绝非 UTF-8 文本：%1").arg(
                        relativePath.isEmpty() ? QString("（围栏内文件）") : relativePath));
        return failRead(error, ErrorCode::ToolEncodingUnsupported,
                        QString("文件编码不是合法 UTF-8，本工具只处理 UTF-8 文本"));
    }

    if (true == truncated)
    {
        // 中文截断标记：明确告知模型"内容不完整"，不静默截断（T-11）
        text += QString("\n\n[内容已截断：仅返回前 %1 字节]").arg(limit);
    }

    result->text = text;
    result->meta.insert(QString("bytes"), data.size());
    result->meta.insert(QString("size"), static_cast<double>(fileSize));
    result->meta.insert(QString("truncated"), truncated);

    log.debug(QString("axon.tool"),
              QString("file_read 完成：%1 字节，截断=%2")
                  .arg(data.size())
                  .arg(truncated ? QString("是") : QString("否")));
    return true;
}

} // namespace axon
