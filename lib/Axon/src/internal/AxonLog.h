/**
 * @file   AxonLog.h
 * @brief  库内日志器（私有）：按级别阈值过滤、统一 `[模块] 描述` 前缀、强制脱敏。
 *
 * 设计依据：docs/design_zh.md §12.4（R 裁决）、04 分册 §6.4/§6.5、02 分册 §7.1、
 * 03 分册 §5.7、AGENTS.md §8。
 *
 * 硬约束（实现与评审共同遵守）：
 * - **无全局可变状态**：级别随值对象传入，不读环境变量、不读文件、
 *   不安装/卸载全局消息处理器（04 分册 §3.7/§6.4）。
 * - **只走 Qt 消息系统**：`qDebug` / `qInfo` / `qWarning` / `qCritical`。
 *   A-04 用例通过 `qInstallMessageHandler` 捕获 critical，因此不得改用自建输出通道。
 * - **统一前缀**：`[模块] 中文描述`，模块取 `axon.client` / `axon.request` /
 *   `axon.stream` / `axon.provider` / `axon.tool` / `axon.net`（04 分册 §6.4）。
 * - **脱敏**：密钥与 `Authorization` 一律不出现在日志里；URL 只输出 scheme+host+path；
 *   错误体/长文本按固定上限截断（常量见下）。
 * - **禁止 silent fail**：调用方在错误分支至少留一条日志或一个 `Error` 终态。
 *
 * 本头是私有头（`src/internal/`），不进安装包、不被公开头包含。
 */
#ifndef AXON_AXONLOG_H
#define AXON_AXONLOG_H

#include <QtCore/QString>

#include <Axon/Config.h>

namespace axon {
namespace internal {

/// 错误体、服务端响应片段等长文本的固定截断上限（字符数）。
constexpr int kLogBodyMaxChars = 512;

/// 工具参数原文的固定截断上限（字符数；03 分册 §5.7：开启 logToolArguments 也只记前 256 字符）。
constexpr int kLogArgMaxChars = 256;

/**
 * @brief 库内日志器：值语义（可拷贝、可跨线程按值传递）、无全局状态。
 *
 * 用法：在 `ClientPrivate` 里按 `config.logging.level` 构造一次，需要日志的类按值持有副本：
 *
 * @code
 * internal::AxonLog log(config.logging.level);
 * log.debug(QString("axon.request"), QString("开始组装请求"));
 * log.critical(QString("axon.request"), QString("取消兜底超时，强制进入 Cancelled"));
 * @endcode
 *
 * 线程：所有方法都是 `const`、无共享可变状态，可在任意线程调用（Qt 消息处理器自身线程安全）。
 */
class AxonLog
{
public:
    /**
     * @brief 构造日志器。
     * @param level 输出阈值；低于该级别的消息被丢弃。默认 `Info`（与 `LoggingConfig` 一致）。
     */
    explicit AxonLog(LogLevel level = LogLevel::Info);

    /**
     * @brief 当前输出阈值。
     * @return 构造时传入的级别
     */
    LogLevel level() const;

    /**
     * @brief 按阈值判断某个级别是否会输出（调用方借此跳过昂贵的消息拼接）。
     * @param level 待判断的消息级别
     * @return true 会输出；false 被丢弃（阈值为 `Off` 时恒为 false）
     */
    bool isEnabled(LogLevel level) const;

    /**
     * @brief 调试日志（帧级细节，默认关闭）。
     * @param module  模块标识（如 `axon.stream`），**不带**方括号
     * @param message 中文描述；写入前统一脱敏
     */
    void debug(const QString &module, const QString &message) const;

    /**
     * @brief 常规信息（状态变化）。
     * @param module  模块标识（如 `axon.request`），**不带**方括号
     * @param message 中文描述；写入前统一脱敏
     */
    void info(const QString &module, const QString &message) const;

    /**
     * @brief 可恢复异常（warning）。
     * @param module  模块标识（如 `axon.tool`），**不带**方括号
     * @param message 中文描述；写入前统一脱敏
     */
    void warning(const QString &module, const QString &message) const;

    /**
     * @brief 不可恢复异常（critical）；取消兜底到期等必须走本级别（A-04）。
     * @param module  模块标识（如 `axon.request`），**不带**方括号
     * @param message 中文描述；写入前统一脱敏
     */
    void critical(const QString &module, const QString &message) const;

    /**
     * @brief URL 脱敏：只保留 scheme、host 与 path。
     * @param url 原始 URL（可能含查询串、片段、用户名/密码）
     * @return `scheme://host[:port]/path`；空串或非法 URL 返回固定占位文本，**绝不回显原文**
     */
    static QString redactUrl(const QString &url);

    /**
     * @brief 文本脱敏：过滤 `Bearer` 令牌、`sk-` 前缀密钥与 JSON 中的密钥/Authorization 字段。
     * @param text 原始文本
     * @return 脱敏后的文本（入参不改动）
     */
    static QString redactSecrets(const QString &text);

    /**
     * @brief 长文本（错误体/响应片段）处理：先脱敏、再截断到固定上限。
     * @param text     原始文本
     * @param maxChars 上限（字符数）；`<= 0` 时取 `kLogBodyMaxChars`
     * @return 未超限时等于 `redactSecrets(text)`；超限时保留前 `maxChars` 个字符并追加中文截断标记
     */
    static QString snippet(const QString &text, int maxChars = kLogBodyMaxChars);

private:
    /**
     * @brief 统一出口：阈值过滤 + 前缀 + 脱敏 + 按级别写 Qt 消息系统。
     * @param level   消息级别
     * @param module  模块标识（不带方括号）
     * @param message 中文描述
     * @note 不叫 `emit`：`emit` 是 Qt 的空宏（`qobjectdefs.h`），用作函数名会被预处理掉。
     */
    void writeLog(LogLevel level, const QString &module, const QString &message) const;

    LogLevel m_level;  ///< 输出阈值（值成员，不构成全局状态）
};

} // namespace internal
} // namespace axon

#endif // AXON_AXONLOG_H
