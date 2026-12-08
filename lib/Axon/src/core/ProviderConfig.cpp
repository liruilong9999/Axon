/**
 * @file   ProviderConfig.cpp
 * @brief  后端配置值对象（`axon::ProviderConfig`）的密钥存取与诊断序列化。
 *
 * 设计依据：docs/design_zh.md §6.2/§12.4（R-3、R-9）、01 分册 §3.3、02 分册 §4.3/§4.4、
 *           03 分册 §6.2/§6.5，以及 `lib/Tests/tst_config.cpp` 的契约。
 *
 * 覆盖用例 ↔ 实现点：
 * - `toJson_masksApiKey` → 未配置输出空串、已配置固定输出 `"***"`，序列化文本里不出现原文；
 * - `fromJson_doesNotReadApiKey` → `Config::fromJson` 不调用 `setApiKey`（本文件不提供反向入口，
 *   密钥只能由宿主在 example 侧注入，R-3）；
 * - `toJson_roundTripsThroughFromJson` → `toJson()` 的键与 `Config::fromJson` 读取的键一一对应。
 *
 * 安全：密钥只在私有成员 `m_apiKey` 里；本文件不写日志、不进 Error、不进 JSON 原文。
 *
 * 本文件是核心域实现（零 I/O）：不读文件、不读环境变量、不碰网络。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <Axon/ProviderConfig.h>

#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>

namespace axon {

namespace {

/// `toJson()` 中密钥字段名（未配置时输出空串，已配置输出打码占位）
const char *const kApiKeyField = "apiKey";

/// 密钥打码占位文本（与 R-3 一致，宿主可据此区分"没配"与"配了"）
const char *const kMaskedApiKey = "***";

} // namespace

void ProviderConfig::setApiKey(const QString &apiKey)
{
    // 唯一载体：只做值拷贝；不校验格式、不记日志、不落盘（R-3）
    m_apiKey = apiKey;
}

QString ProviderConfig::apiKey() const
{
    // 返回副本：调用方持有返回值时不受后续 setApiKey() 影响
    return m_apiKey;
}

QJsonObject ProviderConfig::toJson() const
{
    QJsonObject json;

    // 基础字段（键名与 Config::fromJson 读取的键一致，保证 toJson→fromJson 往返）
    json.insert(QString("type"), type);
    json.insert(QString("baseUrl"), baseUrl);
    json.insert(QString("model"), model);
    json.insert(QString("apiKeyEnv"), apiKeyEnv);
    json.insert(QString("cancelFallbackMs"), cancelFallbackMs);
    json.insert(QString("requestTimeoutMs"), requestTimeoutMs);
    json.insert(QString("connectTimeoutMs"), connectTimeoutMs);
    json.insert(QString("streamIdleTimeoutMs"), streamIdleTimeoutMs);
    json.insert(QString("maxRetries"), maxRetries);
    json.insert(QString("retryBackoffMs"), retryBackoffMs);
    json.insert(QString("maxRetryBackoffMs"), maxRetryBackoffMs);

    // 附加请求头：值可能是密钥（如 Authorization），只输出键与"已脱敏"标记，不回显值
    QJsonObject headers;
    QHash<QString, QString>::const_iterator headerIter = extraHeaders.constBegin();
    for (; extraHeaders.constEnd() != headerIter; ++headerIter)
    {
        headers.insert(headerIter.key(), QString(kMaskedApiKey));
    }
    json.insert(QString("extraHeaders"), headers);

    // 厂商扩展字段：原样输出（可能含 thinking 预设，供回灌排查）
    json.insert(QString("extraBody"), extraBody);

    // 密钥：未配置输出空串，已配置输出 "***"（原文绝不出现）
    json.insert(QString(kApiKeyField),
                m_apiKey.isEmpty() ? QString("") : QString(kMaskedApiKey));

    return json;
}

} // namespace axon
