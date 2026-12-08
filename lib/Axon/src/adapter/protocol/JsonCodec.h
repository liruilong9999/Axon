/**
 * @file   JsonCodec.h
 * @brief  OpenAI 兼容协议的 JSON 编解码：请求体组装、流式分片解析、完整响应解析。
 *
 * 设计依据：02 分册 §3.2（请求体与组装规则）、§3.3（响应体与 usage）、§5.3（delta 与
 * finish_reason）、§6.2（tool_calls 分片）、裁决 R-2（流式/非流式同源）、R-9（extraBody）。
 *
 * 边界（重要）：
 * - **纯函数**：无 IO、无状态、不抛异常；任意线程可调用，测试可直接打。
 * - **只消费 `ChatRequest`**：绝不读 `ProviderConfig::extraBody` 做二次合并
 *   （合并属核心域职责，P-20 锁死"适配器只原样并入请求顶层键"）。
 * - 不拼字符串：全程 `QJsonObject` + `QJsonDocument::Compact`，避免引号与中文转义错误。
 * - 未知字段一律忽略（向前兼容）；`usage` 缺失记 0，**不估算**。
 */
#ifndef AXON_JSONCODEC_H
#define AXON_JSONCODEC_H

#include <QtCore/QByteArray>
#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QString>

#include <Axon/ProviderConfig.h>
#include <Axon/Types.h>

namespace axon {
namespace internal {

/**
 * @brief 一个流式分块里的增量内容（只含本片**新增**片段）。
 */
struct StreamDelta
{
    bool hasContent = false;                ///< 本片是否带非空正文
    QString content;                        ///< 正文增量

    bool hasReasoning = false;              ///< 本片是否带非空思维链
    QString reasoning;                      ///< 思维链增量（`reasoning_content`）

    bool hasFinishReason = false;           ///< 本片是否带非空 `finish_reason`
    FinishReason finishReason = FinishReason::Unknown;  ///< 归一化后的结束原因

    bool hasUsage = false;                  ///< 本片是否带 `usage` 对象
    TokenUsage usage;                       ///< 用量（只认最后一次非空值，由调用方覆盖）
};

/**
 * @brief 一个 `tool_calls[]` 分片（按 `index` 交错到达）。
 */
struct ToolCallDelta
{
    int index = 0;          ///< 分片归属的调用序号（聚合键）
    QString id;             ///< 调用 ID（只信任首个非空值）
    QString name;           ///< 函数名（只信任首个非空值）
    QString arguments;      ///< 参数 JSON **文本**片段（拼接，不是对象合并）
};

/**
 * @brief 一个流式分块（`object = "chat.completion.chunk"`）的解析结果。
 */
struct StreamChunk
{
    bool valid = false;              ///< 结构是否可识别（JSON 对象且非纯噪声）；false 计一次坏帧
    StreamDelta delta;               ///< 增量内容
    QList<ToolCallDelta> toolCalls;  ///< 本片的工具调用分片（可为空）
};

/**
 * @brief 完整响应（`object = "chat.completion"`）的解析结果。
 */
struct CompletionResult
{
    bool valid = false;                 ///< 是否是可用的 `chat.completion` 结构（`choices` 非空）
    QString content;                    ///< 正文（全文）
    QString reasoning;                  ///< 思维链（`reasoning_content`）
    QList<ToolCall> toolCalls;          ///< 完整工具调用（按服务端顺序）
    FinishReason finishReason = FinishReason::Unknown;  ///< 归一化后的结束原因
    TokenUsage usage;                   ///< 用量；服务端未返回时各字段为 0
};

/**
 * @brief 组装请求体（02 §3.2）。
 * @param request 核心域组装好的请求（只读）
 * @param config  后端配置快照（只取 `model` 兜底；**不读** `extraBody`）
 * @return `QJsonDocument::Compact` 序列化后的请求体字节
 *
 * 规则（顺序即优先级）：
 * 1. `model`（`request.model` 非空优先，否则 `config.model`）、`messages`、`stream`；
 *    `stream == true` 才写 `stream_options.include_usage`（DeepSeek 对"无 stream 的
 *    stream_options"直接 400）。
 * 2. 采样字段只在调用方给了有效值时写：`maxTokens > 0`、`temperature >= 0`。
 * 3. `tools` 非空才写 `tools` 与 `tool_choice=auto`；为空时两者都不写。
 * 4. `request.extraBody` 原样并入**顶层**：同名键覆盖非厂商字段、不套娃、不深合并。
 * 5. `reasoning_content` 只在请求带 `tools` 时回传（DeepSeek 强制要求，P-17）；
 *    空正文的 assistant 消息写 `content: null`（部分网关把空串当有内容）。
 */
QByteArray buildRequestBody(const ChatRequest &request, const ProviderConfig &config);

/**
 * @brief 解析一个流式分块。
 * @param jsonBytes `data:` 行拼接后的原始 JSON 字节（完整帧，UTF-8）
 * @return 解析结果；`valid == false` 表示该帧是坏帧（调用方计数，连续 3 帧才 `ParseError`）
 */
StreamChunk parseStreamChunk(const QByteArray &jsonBytes);

/**
 * @brief 解析完整响应（非流式，或流式请求降级到 `application/json`）。
 * @param jsonBytes 完整响应体字节
 * @return 解析结果；`valid == false` 表示结构缺失（`choices` 缺失或为空）→ `ParseError`
 */
CompletionResult parseCompletion(const QByteArray &jsonBytes);

/**
 * @brief `finish_reason` 归一化（02 §3.3）。
 * @param value 线上字符串（如 `stop` / `tool_calls` / `insufficient_system_resource`）
 * @return 枚举值；未知取值归 `FinishReason::Unknown`（不视为错误）
 */
FinishReason finishReasonFromWire(const QString &value);

/**
 * @brief `FinishReason` 的线上名称（只用于日志与错误消息，不参与请求体）。
 * @param reason 枚举值
 * @return 小写字符串；`Unknown` 返回 `unknown`
 */
QString finishReasonToWire(FinishReason reason);

/**
 * @brief 解析 `usage` 对象（02 §3.3，取并集并容错）。
 * @param usage `usage` JSON 对象（可为空对象）
 * @return 用量；字段缺失记 0，不估算
 *
 * 兼容点：缓存命中优先取 DeepSeek 别名 `prompt_cache_hit_tokens`，
 * 其次 `prompt_tokens_details.cached_tokens`；思维链取 `completion_tokens_details.reasoning_tokens`。
 */
TokenUsage usageFromJson(const QJsonObject &usage);

} // namespace internal
} // namespace axon

#endif // AXON_JSONCODEC_H
