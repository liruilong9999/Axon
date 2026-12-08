/**
 * @file   ProviderConfig.h
 * @brief  后端（provider）配置值对象：后端类型、地址、模型、密钥、超时与厂商扩展字段。
 *
 * 设计依据：docs/design_zh.md §6.2、02 分册 §4、03 分册 §6.1/§6.2/§6.5。
 *
 * 边界（重要）：
 * - 本类只**承载字段**，不做 I/O（不读文件、不读环境变量、无全局单例）。
 * - 字段级校验（scheme、范围、未知 provider 类型）归 `Config::validate()`（03 分册）；
 *   `baseUrl` 的规范化（补 `/chat/completions`、不猜 `/v1`）归协议适配器（02 分册 §3.4）。
 * - **密钥不进 JSON**：`toJson()` 把 `apiKey` 打码为 `"***"`，JSON 里只有 `apiKeyEnv` 变量名（R-3）。
 *
 * 默认值与 DeepSeek 预设的关系（m-13 裁决）：
 * - 成员初始值是**中性默认**：通用、不绑定任何厂商（本类 `extraBody` 默认为**空对象**）。
 * - **DeepSeek 预设只由 `Config::deepSeekDefaults()` 物化**：它把 `extraBody` 填成
 *   `{"thinking":{"type":"disabled"}}`（关闭 DeepSeek 思考模式，保证"默认行为 = OpenAI 行为"）。
 * - 因此**裸 `ProviderConfig{}`（或裸 `Config{}`）不是 DeepSeek 预设**：直接手工构造只得到中性值对象，
 *   需要预设时请用 `Config::deepSeekDefaults()` 再覆盖个别字段。
 *
 * 默认值与规则（字段级默认写在成员初始值上，这里补充"为什么"）：
 * | 字段 | 默认 | 规则与理由 |
 * | --- | --- | --- |
 * | `type` | `"openai-compatible"` | 一期只支持这一种；未知值由 `Config::validate()` 报 `ConfigUnknownProvider` |
 * | `baseUrl` | `"https://api.deepseek.com"` | 必须 https；http 仅允许 localhost/127.0.0.1/::1（本地模型） |
 * | `model` | `"deepseek-flash"` | 模型名是配置值不是协议常量；`deepseek-chat` 等旧名是历史别名 |
 * | `cancelFallbackMs` | 30000 | 取消后等 provider 终态的兜底，超时由核心域强制 `cancelled()`（R-12） |
 * | `requestTimeoutMs` | 0 | **0 = 不设总时长**；任何非 0 值都会掐断长回答，只应由调用方按场景开启 |
 * | `connectTimeoutMs` | 10000 | 请求发出到收到响应头 |
 * | `streamIdleTimeoutMs` | 120000 | 刻意取大：思考模式首个 token 可能等数分钟，且第三方网关多数不发 `: keep-alive` |
 * | `maxRetries` | 0 | v1 **不实现**重试循环，字段保留；库只用 `retryable`/`retryAfterMs` 把决定权交给调用方 |
 * | `extraBody` | **空对象** | DeepSeek 预设由 `Config::deepSeekDefaults()` 物化为 `{"thinking":{"type":"disabled"}}`；裸构造不带预设 |
 */
#ifndef AXON_PROVIDERCONFIG_H
#define AXON_PROVIDERCONFIG_H

#include <QtCore/QHash>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <Axon/Export.h>

namespace axon {

/**
 * @brief 后端与网络参数值对象（可拷贝、可跨线程按值传递）。
 *
 * 语义与所有权：
 * - **值类型**：随 `Config` 按值传递；拷贝包含密钥（私有成员 `m_apiKey` 一并复制），
 *   因此本对象**不要**放进日志或跨进程传递。
 * - **所有权**：调用方按值持有，无所有权转移；库内部只在装配 `Client` 时读取快照。
 * - 线程：按值跨线程传递是安全的；**同一实例的并发读写不安全**（需要时请按值传递或自行加锁）。
 *
 * 导出理由（m-14）：`setApiKey` / `apiKey` / `toJson` 在库内 `.cpp` 定义，
 * 动态库模式下使用方需要 `dllimport` 才能解析符号。
 */
class AXON_EXPORT ProviderConfig
{
public:
    QString type = QString("openai-compatible");             ///< 后端类型标识；默认 "openai-compatible"；空串非法（`Config::validate()` 报 `ConfigInvalidValue`）
    QString baseUrl = QString("https://api.deepseek.com");    ///< 接口根地址（QString，非 QUrl）；默认 DeepSeek 官方入口；空串或非 http(s) 由 `Config::validate` 报 `ConfigInvalidValue`；可含路径前缀
    QString model = QString("deepseek-flash");                ///< 模型名；默认 "deepseek-flash"；空串非法（`ConfigInvalidValue`）；`ChatRequest::model` 非空时覆盖本值
    QString apiKeyEnv = QString("DEEPSEEK_API_KEY");          ///< 密钥来源的环境变量名（仅拼错误提示，库绝不读取）；默认 "DEEPSEEK_API_KEY"；可为空（错误消息里就不提变量名）
    int cancelFallbackMs = 30000;                             ///< 取消兜底时长（毫秒）；默认 30000；范围 1000–300000；由核心域消费
    int requestTimeoutMs = 0;                                 ///< 单次请求总时长上限（毫秒）；默认 0 = 不设；范围 0–600000；由核心域消费
    int connectTimeoutMs = 10000;                             ///< 建立连接超时（毫秒）；默认 10000；范围 1000–120000；由适配器计时
    int streamIdleTimeoutMs = 120000;                         ///< 流式空闲超时（毫秒，keep-alive 注释视为活跃）；默认 120000；范围 1000–600000
    int maxRetries = 0;                                       ///< 自动重试次数上限；默认 0；范围 0–5；v1 不实现重试循环
    int retryBackoffMs = 500;                                 ///< 指数退避基数（毫秒）；默认 500；范围 100–10000；仅作参数保留
    int maxRetryBackoffMs = 8000;                             ///< 指数退避上限（毫秒）；默认 8000；须不小于 retryBackoffMs
    QHash<QString, QString> extraHeaders;                     ///< 附加请求头（字符串键值）；默认空；**禁止**在此放密钥（如 `Authorization`）
    QJsonObject extraBody;                                    ///< 厂商扩展字段，原样并入请求体；默认**空对象**（中性）；DeepSeek 预设由 `Config::deepSeekDefaults()` 物化为 `{"thinking":{"type":"disabled"}}`；裸构造本对象**不带**预设

    /**
     * @brief 写入密钥（唯一载体，R-3）。
     * @param apiKey 密钥明文；空串表示"未配置"，首次请求前会以 `ConfigMissingApiKey` 失败。
     * @note 本方法不记日志、不校验格式；请勿把密钥写入 JSON 配置文件。
     * @note 同一实例的并发写不安全；请在装配阶段（单线程）写入，或按值传递副本。
     */
    void setApiKey(const QString &apiKey);

    /**
     * @brief 读取密钥明文。
     * @return 当前密钥；未配置时为空串。**不要**把它写进日志或错误消息。
     * @note 返回值是副本；它不受后续 `setApiKey()` 影响。
     */
    QString apiKey() const;

    /**
     * @brief 诊断输出：字段快照，密钥打码。
     * @return JSON 对象；`apiKey` 字段固定输出 `"***"`（未配置时输出空串，便于区分"没配"与"配了"）。
     * @note 仅用于排查与示例展示，不保证字段顺序，也不承诺可作为配置回灌（`Config::fromJson` 不读密钥）。
     */
    QJsonObject toJson() const;

private:
    QString m_apiKey;                                         ///< 密钥明文（私有持有；不进 JSON、不进日志、不进 Error）
};

} // namespace axon

#endif // AXON_PROVIDERCONFIG_H
