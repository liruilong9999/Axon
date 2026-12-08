/**
 * @file   AxonLog.cpp
 * @brief  库内日志器实现：级别过滤、统一前缀、Qt 消息系统输出与脱敏辅助。
 *
 * 设计依据：04 分册 §6.4、02 分册 §7.1、03 分册 §5.7、AGENTS.md §8。
 * 日志由宿主已有的 Qt 消息处理器输出——库内**不安装** `qInstallMessageHandler`
 * （04 分册 §3.7），只负责拼前缀、按 `Config.logging.level` 过滤与脱敏。
 */
#include "AxonLog.h"

#include <QtCore/QDebug>
#include <QtCore/QRegularExpression>
#include <QtCore/QUrl>

namespace axon {
namespace internal {

namespace {

/**
 * @brief 组装统一日志前缀 `[模块] 描述`。
 * @param module  模块标识；为空时退化为 `[axon]`
 * @param message 中文描述（调用方已脱敏，或由 `AxonLog::writeLog()` 统一脱敏）
 * @return 带前缀的完整日志行
 */
QString withModulePrefix(const QString &module, const QString &message)
{
    // 模块缺失时退化为库级标识，避免出现 "[] " 这种无上下文日志
    if (true == module.isEmpty()) {
        return QString("[axon] ") + message;
    }
    return QString("[") + module + QString("] ") + message;
}

} // namespace

AxonLog::AxonLog(LogLevel level)
    : m_level(level)
{
}

LogLevel AxonLog::level() const
{
    return m_level;
}

bool AxonLog::isEnabled(LogLevel level) const
{
    // 请求级别本身为 Off 没有意义：不输出
    if (LogLevel::Off == level) {
        return false;
    }
    // 库内日志关闭：连 critical 也不输出（03 分册 §6.2）
    if (LogLevel::Off == m_level) {
        return false;
    }
    // LogLevel 的枚举顺序即严重度顺序（Debug < Info < Warning < Critical < Off）
    return static_cast<int>(level) >= static_cast<int>(m_level);
}

void AxonLog::debug(const QString &module, const QString &message) const
{
    writeLog(LogLevel::Debug, module, message);
}

void AxonLog::info(const QString &module, const QString &message) const
{
    writeLog(LogLevel::Info, module, message);
}

void AxonLog::warning(const QString &module, const QString &message) const
{
    writeLog(LogLevel::Warning, module, message);
}

void AxonLog::critical(const QString &module, const QString &message) const
{
    writeLog(LogLevel::Critical, module, message);
}

void AxonLog::writeLog(LogLevel level, const QString &module, const QString &message) const
{
    // 低于阈值直接丢弃（Off 时全部丢弃）
    if (false == isEnabled(level)) {
        return;
    }

    const QString line = withModulePrefix(module, redactSecrets(message));  ///< 统一前缀 + 脱敏
    switch (level)
    {
    // 调试级：帧级细节
    case LogLevel::Debug:
        qDebug().noquote() << line;
        break;
    // 信息级：状态变化
    case LogLevel::Info:
        qInfo().noquote() << line;
        break;
    // 告警级：可恢复异常
    case LogLevel::Warning:
        qWarning().noquote() << line;
        break;
    // 严重级：不可恢复异常（A-04 靠 qInstallMessageHandler 捕获本级别）
    case LogLevel::Critical:
        qCritical().noquote() << line;
        break;
    // 关闭级：阈值过滤已排除，这里保持显式分支，覆盖全部枚举值
    case LogLevel::Off:
    default:
        break;
    }
}

QString AxonLog::redactUrl(const QString &url)
{
    // 空串没有可脱敏内容，直接给固定占位
    if (true == url.isEmpty()) {
        return QString("<空 URL>");
    }

    const QUrl parsed(url, QUrl::StrictMode);  ///< 严格模式解析：不猜、不修复
    // 非法 URL（含非法 scheme、缺 host）的原文可能夹带密钥或用户信息：一律不回显
    if ((false == parsed.isValid())
        || (true == parsed.scheme().isEmpty())
        || (true == parsed.host().isEmpty()))
    {
        return QString("<非法 URL，已省略>");
    }

    // 只保留 scheme、host、path：去掉用户名/密码、查询串与片段（查询串可能带 api_key 等参数）
    return parsed.toDisplayString(QUrl::RemoveUserInfo | QUrl::RemoveQuery | QUrl::RemoveFragment);
}

QString AxonLog::redactSecrets(const QString &text)
{
    // 空串无需脱敏
    if (true == text.isEmpty()) {
        return text;
    }

    QString redacted = text;  ///< 脱敏结果（入参不改动）

    // 1) `Authorization: Bearer <令牌>` → `Bearer ***`
    static const QRegularExpression bearerPattern(QString("(?i)(bearer\\s+)[^\\s\"',;}]+"));  ///< 令牌模式
    redacted.replace(bearerPattern, QString("\\1***"));

    // 2) JSON 里的 "apiKey" / "api_key" / "authorization" 字段值 → "***"
    static const QRegularExpression jsonSecretPattern(  ///< JSON 密钥字段模式
        QString("(?i)(\"(?:api[_-]?key|authorization)\"\\s*:\\s*)\"[^\"]*\""));
    redacted.replace(jsonSecretPattern, QString("\\1\"***\""));

    // 3) 常见的 `sk-` 前缀密钥（DeepSeek/OpenAI 风格）→ `sk-***`
    static const QRegularExpression skPattern(QString("sk-[A-Za-z0-9_-]{6,}"));  ///< sk 前缀密钥模式
    redacted.replace(skPattern, QString("sk-***"));

    return redacted;
}

QString AxonLog::snippet(const QString &text, int maxChars)
{
    const int limit = (0 < maxChars) ? maxChars : kLogBodyMaxChars;  ///< 实际截断上限（字符）
    const QString redacted = redactSecrets(text);                    ///< 先脱敏，避免截断破坏令牌匹配
    // 未超限：原样返回脱敏结果
    if (redacted.size() <= limit) {
        return redacted;
    }

    // 超限：保留头部并追加中文截断标记，不静默截断
    return redacted.left(limit) + QString("…（已截断，脱敏后共 %1 字符）").arg(redacted.size());
}

} // namespace internal
} // namespace axon
