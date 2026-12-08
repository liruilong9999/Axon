/**
 * @file   ErrorMapper.cpp
 * @brief  `ErrorMapper` 实现：状态码/传输错误归类、OpenAI 错误体解析、`Retry-After`、脱敏。
 *
 * 设计依据：02 分册 §7.1 / §7.2 / §7.3 / §4.3。
 *
 * 脱敏口径：所有进 `Error` 的文本都过 `AxonLog::snippet()`（先脱敏、再截断到 512 字符）；
 * 因此即使服务端在错误体里回显密钥，也只会出现 `sk-***` 或 `Bearer ***`（P-11 锁死）。
 * 不打印请求头、不打印完整响应体。
 *
 * 未编译验证（仓库无 C++/Qt 套件）。
 */
#include "ErrorMapper.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>

#include "internal/AxonLog.h"

namespace axon {
namespace internal {

namespace {

/// 该错误码是否值得重试（02 §7.1；只表达语义，库不内置重试循环）
bool isRetryableCode(ErrorCode code)
{
    if (ErrorCode::RateLimited == code)
    {
        return true;
    }
    if (ErrorCode::ServerError == code)
    {
        return true;
    }
    return false;
}

/// 按状态码给中文兜底提示（错误体没有 `error.message` 时使用）
QString fallbackMessage(int status)
{
    if (401 == status || 403 == status)
    {
        return QString("鉴权失败：请检查 API Key 是否正确，或密钥是否已失效");
    }
    if (402 == status)
    {
        return QString("额度不足：请检查账户余额");
    }
    if (400 == status || 413 == status || 422 == status)
    {
        return QString("请求不合法：请检查 baseUrl、模型名与请求参数（服务端拒绝了本次请求）");
    }
    if (429 == status)
    {
        return QString("请求被限流：请稍后重试（服务端返回了 Retry-After 时以其为准）");
    }
    if (300 <= status && 400 > status)
    {
        return QString("服务端返回重定向（HTTP %1）：请检查 baseUrl 是否正确（本库不跟随重定向）")
            .arg(status);
    }
    if (500 <= status && 600 > status)
    {
        return QString("服务端错误（HTTP %1）：请稍后重试").arg(status);
    }
    return QString("请求失败（HTTP %1）：请检查 baseUrl 与网络环境").arg(status);
}

} // namespace

ErrorCode codeForHttpStatus(int status)
{
    if (401 == status || 403 == status)
    {
        return ErrorCode::AuthFailed;
    }
    if (402 == status)
    {
        return ErrorCode::QuotaExceeded;
    }
    if (400 == status || 413 == status || 422 == status)
    {
        return ErrorCode::BadRequest;
    }
    if (429 == status)
    {
        return ErrorCode::RateLimited;
    }
    if (500 <= status && 600 > status)
    {
        return ErrorCode::ServerError;
    }
    // 其它非 2xx（含 3xx 与未列出的 4xx）：按"请求不合法"处理，错误消息提示检查 baseUrl
    return ErrorCode::BadRequest;
}

Error mapHttpError(int status, const QByteArray &body, const QMap<QString, QString> &headers)
{
    Error error;
    error.code = codeForHttpStatus(status);
    error.httpStatus = status;
    error.retryable = isRetryableCode(error.code);
    error.retryAfterMs = parseRetryAfterMs(headerValue(headers, QString("Retry-After")));

    // 尝试解析 OpenAI 风格错误体 {"error":{"message":..,"type":..,"code":..}}
    QString message;
    QString detail;
    const QJsonDocument document = QJsonDocument::fromJson(body);
    if (true == document.isObject())
    {
        const QJsonObject root = document.object();
        const QJsonObject errorObject = root.value(QString("error")).toObject();
        message = errorObject.value(QString("message")).toString();
        const QString type = errorObject.value(QString("type")).toString();
        const QString serverCode = errorObject.value(QString("code")).toString();
        if (false == type.isEmpty())
        {
            detail = QString("type=") + type;
        }
        if (false == serverCode.isEmpty())
        {
            detail += (true == detail.isEmpty()) ? QString("code=") : QString("; code=");
            detail += serverCode;
        }
        // 个别网关把 message 放在顶层
        if (true == message.isEmpty())
        {
            message = root.value(QString("message")).toString();
        }
    }

    if (true == message.isEmpty())
    {
        message = fallbackMessage(status);
    }
    // message 可直接展示：脱敏 + 截断（错误体可能回显部分请求，含密钥）
    error.message = AxonLog::snippet(message);

    if (true == detail.isEmpty())
    {
        // 没有 type/code 时留一段脱敏响应片段，便于排查（≤ 512 字符）
        error.detail = QString("响应片段：") + AxonLog::snippet(QString::fromUtf8(body));
    }
    else
    {
        error.detail = detail;
    }
    return error;
}

Error mapNetworkError(int networkError)
{
    Error error;
    error.httpStatus = 0;
    error.retryable = true;
    if (4 == networkError)
    {
        // 与 QNetworkReply::TimeoutError 对齐：适配器把连接阶段超时标注为 detail=connect
        error.code = ErrorCode::Timeout;
        error.message = QString("连接超时：未能与服务端建立连接，请检查网络与 baseUrl");
        error.detail = QString("connect");
        return error;
    }

    error.code = ErrorCode::NetworkError;
    error.message = QString("网络错误：连接服务端失败（DNS、TLS 或连接被中断），请检查网络与 baseUrl");
    error.detail = QString("networkError=%1").arg(networkError);
    return error;
}

int parseRetryAfterMs(const QString &value)
{
    const QString trimmed = value.trimmed();
    if (true == trimmed.isEmpty())
    {
        return 0;
    }

    // 形态一：秒数（RFC 7231 允许整数秒）
    bool ok = false;
    const int seconds = trimmed.toInt(&ok);
    if (true == ok)
    {
        if (0 >= seconds)
        {
            return 0;
        }
        // 上限保护：避免异常大的值溢出 int（毫秒）
        const int maxSeconds = 86400;
        return ((maxSeconds < seconds) ? maxSeconds : seconds) * 1000;
    }

    // 形态二：HTTP 日期（RFC 2822 / IMF-fixdate）
    const QDateTime dateTime = QDateTime::fromString(trimmed, Qt::RFC2822Date);
    if (false == dateTime.isValid())
    {
        return 0;
    }
    const qint64 millis = QDateTime::currentDateTimeUtc().msecsTo(dateTime.toUTC());
    if (0 >= millis)
    {
        return 0;
    }
    const qint64 maxMillis = 86400LL * 1000LL;
    return static_cast<int>((maxMillis < millis) ? maxMillis : millis);
}

QString headerValue(const QMap<QString, QString> &headers, const QString &name)
{
    QMap<QString, QString>::const_iterator it = headers.constBegin();
    for (; it != headers.constEnd(); ++it)
    {
        if (0 == it.key().compare(name, Qt::CaseInsensitive))
        {
            return it.value();
        }
    }
    return QString();
}

} // namespace internal
} // namespace axon
