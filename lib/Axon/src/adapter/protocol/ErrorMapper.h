/**
 * @file   ErrorMapper.h
 * @brief  错误映射：HTTP 状态 / 传输错误码 / `Retry-After` → `axon::Error`（02 分册 §7.1、§7.2）。
 *
 * 设计依据：02 分册 §7.1（映射表）、§7.2（映射规则）、§7.3（超时类别）、§4.3（脱敏硬规则）。
 *
 * 硬规则：
 * - `Error::message` 取服务端 `error.message` 的**脱敏摘要**（可直接展示给用户），
 *   `Error::detail` 只放诊断类型（`error.type` / `error.code`）或脱敏后的响应片段，
 *   两者都**不含密钥**、不打印请求头（R-3、02 §4.3）。
 * - 02 产出的错误 `code` 必须非 `NoError`；`fieldPath` 留空（只由配置/字段级校验填充）。
 * - `retryable` 只表达"值得重试"，不代表库会自动重试（v1 无重试循环，MIN-08）。
 *
 * 纯函数、无状态、不抛异常；只在适配器所属线程使用。
 */
#ifndef AXON_ERRORMAPPER_H
#define AXON_ERRORMAPPER_H

#include <QtCore/QByteArray>
#include <QtCore/QMap>
#include <QtCore/QString>

#include <Axon/Error.h>

namespace axon {
namespace internal {

/**
 * @brief HTTP 状态码 → 错误码（02 §7.1）。
 * @param status HTTP 状态码
 * @return 401/403 → `AuthFailed`；402 → `QuotaExceeded`；400/413/422 → `BadRequest`；
 *         429 → `RateLimited`；5xx → `ServerError`；其余非 2xx（含 3xx）→ `BadRequest`
 */
ErrorCode codeForHttpStatus(int status);

/**
 * @brief 由非 2xx 响应构造错误。
 * @param status  HTTP 状态码（>= 300）
 * @param body    响应体（上限由调用方控制，通常 64 KiB）
 * @param headers 响应头（用于 `Retry-After`）
 * @return 已脱敏、已截断的 `Error`；`httpStatus` 为实际状态码，`retryAfterMs` 由响应头解析
 */
Error mapHttpError(int status, const QByteArray &body, const QMap<QString, QString> &headers);

/**
 * @brief 由传输网络错误码构造错误。
 * @param networkError 与 `QNetworkReply::NetworkError` 数值对齐的整数；0 不应走到这里
 * @return 4（超时）→ `Timeout`（`detail=connect`）；其余 → `NetworkError`；两者 `retryable=true`
 */
Error mapNetworkError(int networkError);

/**
 * @brief 解析 `Retry-After`（秒数或 HTTP 日期两种格式）。
 * @param value 响应头原值
 * @return 毫秒；无法解析或已过期返回 0（不猜、不抛异常）
 */
int parseRetryAfterMs(const QString &value);

/**
 * @brief 大小写不敏感地查响应头的值。
 * @param headers 响应头（服务端大小写不定）
 * @param name    头名（如 `Content-Type`）
 * @return 头值；缺失返回空串
 */
QString headerValue(const QMap<QString, QString> &headers, const QString &name);

} // namespace internal
} // namespace axon

#endif // AXON_ERRORMAPPER_H
