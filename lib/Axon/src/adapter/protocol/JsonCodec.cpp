/**
 * @file   JsonCodec.cpp
 * @brief  `JsonCodec` 实现：请求体组装与流式/完整响应解析（纯函数）。
 *
 * 设计依据：02 分册 §3.2 / §3.3 / §5.3 / §6.2；裁决 R-2 / R-9。
 *
 * 易错点备忘：
 * - `tool_calls[].function.arguments` 是**文本拼接**，不是对象合并（02 §6.2 规则 3）；
 * - `content` 为空的 assistant 消息写 `null`，不写空串；
 * - `reasoning_content` 只在请求带 `tools` 时回传（否则第三方网关报参数错误，P-17）；
 * - `extraBody` 只读 `ChatRequest::extraBody`，**不读** `ProviderConfig::extraBody`（P-20）。
 *
 * 未编译验证（仓库无 C++/Qt 套件）。
 */
#include "JsonCodec.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonValue>

namespace axon {
namespace internal {

namespace {

/// 角色枚举 → 线上字符串
QString roleToWire(MessageRole role)
{
    switch (role)
    {
    case MessageRole::System:
        return QString("system");
    case MessageRole::User:
        return QString("user");
    case MessageRole::Assistant:
        return QString("assistant");
    case MessageRole::Tool:
        return QString("tool");
    default:
        // 枚举值全部覆盖；防御性返回 user，避免未初始化枚举导致空 role
        return QString("user");
    }
}

/// 组装 `tool_calls[]` 数组（assistant 消息携带）
QJsonArray buildToolCalls(const QList<ToolCall> &calls)
{
    QJsonArray array;
    for (int index = 0; index < calls.size(); ++index)
    {
        const ToolCall &call = calls.at(index);
        QJsonObject function;
        function.insert(QString("name"), call.name);
        function.insert(QString("arguments"), call.argumentsJson);

        QJsonObject object;
        object.insert(QString("id"), call.id);
        object.insert(QString("type"), QString("function"));
        object.insert(QString("function"), function);
        array.append(object);
    }
    return array;
}

/**
 * @brief 组装一条消息。
 * @param message 消息值对象
 * @param includeReasoning 是否回传 `reasoning_content`（仅请求带 tools 时为 true）
 */
QJsonObject buildMessage(const ChatMessage &message, bool includeReasoning)
{
    QJsonObject object;
    object.insert(QString("role"), roleToWire(message.role));

    // assistant 的空正文写 null（部分网关把空串当成"有内容"）
    if (MessageRole::Assistant == message.role && true == message.content.isEmpty())
    {
        object.insert(QString("content"), QJsonValue(QJsonValue::Null));
    }
    else
    {
        object.insert(QString("content"), message.content);
    }

    if (true == includeReasoning)
    {
        if (MessageRole::Assistant == message.role && false == message.reasoningContent.isEmpty())
        {
            object.insert(QString("reasoning_content"), message.reasoningContent);
        }
    }

    if (false == message.toolCalls.isEmpty())
    {
        object.insert(QString("tool_calls"), buildToolCalls(message.toolCalls));
    }

    if (MessageRole::Tool == message.role && false == message.toolCallId.isEmpty())
    {
        object.insert(QString("tool_call_id"), message.toolCallId);
    }

    return object;
}

/// 组装 `tools[]` 的一个元素（`{"type":"function","function":{...}}`）
QJsonObject buildToolSpec(const ToolSpec &spec)
{
    QJsonObject function;
    function.insert(QString("name"), spec.name);
    function.insert(QString("description"), spec.description);
    function.insert(QString("parameters"), spec.parameters);

    QJsonObject object;
    object.insert(QString("type"), QString("function"));
    object.insert(QString("function"), function);
    return object;
}

/// 解析 `delta.tool_calls[]` 分片
QList<ToolCallDelta> parseToolCallDeltas(const QJsonValue &value)
{
    QList<ToolCallDelta> deltas;
    if (false == value.isArray())
    {
        return deltas;
    }

    const QJsonArray array = value.toArray();
    for (int index = 0; index < array.size(); ++index)
    {
        const QJsonObject object = array.at(index).toObject();
        if (true == object.isEmpty())
        {
            continue;
        }

        ToolCallDelta delta;
        delta.index = object.value(QString("index")).toInt(0);
        delta.id = object.value(QString("id")).toString();
        const QJsonObject function = object.value(QString("function")).toObject();
        delta.name = function.value(QString("name")).toString();
        // arguments 是文本片段：非字符串（含 null）按空串处理，不在此层报错
        delta.arguments = function.value(QString("arguments")).toString();
        deltas.append(delta);
    }
    return deltas;
}

} // namespace

QByteArray buildRequestBody(const ChatRequest &request, const ProviderConfig &config)
{
    const bool hasTools = (false == request.tools.isEmpty());

    QJsonObject root;
    root.insert(QString("model"),
                (true == request.model.isEmpty()) ? config.model : request.model);

    QJsonArray messages;
    for (int index = 0; index < request.messages.size(); ++index)
    {
        messages.append(buildMessage(request.messages.at(index), hasTools));
    }
    root.insert(QString("messages"), messages);

    root.insert(QString("stream"), request.stream);
    if (true == request.stream)
    {
        // 只在流式时写 stream_options（DeepSeek 对"无 stream"的组合直接 400）
        QJsonObject streamOptions;
        streamOptions.insert(QString("include_usage"), true);
        root.insert(QString("stream_options"), streamOptions);
    }

    // 采样字段：调用方没给就不写（不替用户填魔法值，P-01）
    if (0 < request.maxTokens)
    {
        root.insert(QString("max_tokens"), request.maxTokens);
    }
    if (0.0 <= request.temperature)
    {
        root.insert(QString("temperature"), request.temperature);
    }

    // tools 与 tool_choice 成对出现：没有 tools 时两者都不写（否则服务端 400）
    if (true == hasTools)
    {
        QJsonArray tools;
        for (int index = 0; index < request.tools.size(); ++index)
        {
            tools.append(buildToolSpec(request.tools.at(index)));
        }
        root.insert(QString("tools"), tools);
        root.insert(QString("tool_choice"), QString("auto"));
    }

    // extraBody：核心域已合并完成，这里原样并入顶层（不二次合并、不套娃）
    QJsonObject::const_iterator extraIt = request.extraBody.constBegin();
    for (; extraIt != request.extraBody.constEnd(); ++extraIt)
    {
        root.insert(extraIt.key(), extraIt.value());
    }

    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

StreamChunk parseStreamChunk(const QByteArray &jsonBytes)
{
    StreamChunk chunk;

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (QJsonParseError::NoError != parseError.error || false == document.isObject())
    {
        return chunk;  // valid = false：坏帧（调用方计数，连续 3 帧才 ParseError）
    }

    const QJsonObject root = document.object();

    // usage 可能出现在任意块（DeepSeek 附在最后一个内容块上，部分网关单独发 usage-only 块）
    const QJsonValue usageValue = root.value(QString("usage"));
    if (true == usageValue.isObject())
    {
        chunk.delta.usage = usageFromJson(usageValue.toObject());
        chunk.delta.hasUsage = true;
    }

    const QJsonValue choicesValue = root.value(QString("choices"));
    if (false == choicesValue.isArray())
    {
        // 只有 usage 的块合法；其它结构无法识别，按坏帧处理
        chunk.valid = (true == usageValue.isObject());
        return chunk;
    }

    const QJsonArray choices = choicesValue.toArray();
    if (true == choices.isEmpty())
    {
        // `choices: []` 合法（usage-only 块的常见形态）
        chunk.valid = true;
        return chunk;
    }

    const QJsonObject choice = choices.at(0).toObject();
    // 本库不做 n > 1：只处理 index == 0，其它记 warning 由调用方决定（此处直接忽略）
    if (0 != choice.value(QString("index")).toInt(0))
    {
        chunk.valid = true;
        return chunk;
    }

    const QString finishReason = choice.value(QString("finish_reason")).toString();
    if (false == finishReason.isEmpty())
    {
        chunk.delta.finishReason = finishReasonFromWire(finishReason);
        chunk.delta.hasFinishReason = true;
    }

    const QJsonObject delta = choice.value(QString("delta")).toObject();
    if (true == delta.contains(QString("content")))
    {
        const QJsonValue contentValue = delta.value(QString("content"));
        if (true == contentValue.isString())
        {
            const QString text = contentValue.toString();
            if (false == text.isEmpty())
            {
                chunk.delta.content = text;
                chunk.delta.hasContent = true;
            }
        }
    }
    if (true == delta.contains(QString("reasoning_content")))
    {
        const QJsonValue reasoningValue = delta.value(QString("reasoning_content"));
        if (true == reasoningValue.isString())
        {
            const QString text = reasoningValue.toString();
            if (false == text.isEmpty())
            {
                chunk.delta.reasoning = text;
                chunk.delta.hasReasoning = true;
            }
        }
    }
    chunk.toolCalls = parseToolCallDeltas(delta.value(QString("tool_calls")));

    chunk.valid = true;
    return chunk;
}

CompletionResult parseCompletion(const QByteArray &jsonBytes)
{
    CompletionResult result;

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(jsonBytes, &parseError);
    if (QJsonParseError::NoError != parseError.error || false == document.isObject())
    {
        return result;
    }

    const QJsonObject root = document.object();
    const QJsonValue choicesValue = root.value(QString("choices"));
    // 结构缺失（无 choices / 空数组）→ ParseError（02 §7.2 规则 3）
    if (false == choicesValue.isArray() || true == choicesValue.toArray().isEmpty())
    {
        return result;
    }

    const QJsonObject choice = choicesValue.toArray().at(0).toObject();
    const QJsonObject message = choice.value(QString("message")).toObject();
    result.content = message.value(QString("content")).toString();
    result.reasoning = message.value(QString("reasoning_content")).toString();
    result.finishReason = finishReasonFromWire(choice.value(QString("finish_reason")).toString());
    result.usage = usageFromJson(root.value(QString("usage")).toObject());

    const QJsonArray calls = message.value(QString("tool_calls")).toArray();
    for (int index = 0; index < calls.size(); ++index)
    {
        const QJsonObject callObject = calls.at(index).toObject();
        const QJsonObject function = callObject.value(QString("function")).toObject();

        ToolCall call;
        call.id = callObject.value(QString("id")).toString();
        call.name = function.value(QString("name")).toString();
        call.argumentsJson = function.value(QString("arguments")).toString();
        result.toolCalls.append(call);
    }

    result.valid = true;
    return result;
}

FinishReason finishReasonFromWire(const QString &value)
{
    if (QString("stop") == value)
    {
        return FinishReason::Stop;
    }
    if (QString("length") == value)
    {
        return FinishReason::Length;
    }
    if (QString("tool_calls") == value)
    {
        return FinishReason::ToolCalls;
    }
    if (QString("content_filter") == value)
    {
        return FinishReason::ContentFilter;
    }
    if (QString("insufficient_system_resource") == value)
    {
        return FinishReason::InsufficientResource;
    }
    if (QString("aborted") == value)
    {
        return FinishReason::Aborted;
    }
    // 未知取值（含厂商新增）不视为错误
    return FinishReason::Unknown;
}

QString finishReasonToWire(FinishReason reason)
{
    switch (reason)
    {
    case FinishReason::Stop:
        return QString("stop");
    case FinishReason::Length:
        return QString("length");
    case FinishReason::ToolCalls:
        return QString("tool_calls");
    case FinishReason::ContentFilter:
        return QString("content_filter");
    case FinishReason::InsufficientResource:
        return QString("insufficient_system_resource");
    case FinishReason::Aborted:
        return QString("aborted");
    case FinishReason::Unknown:
        return QString("unknown");
    default:
        return QString("unknown");
    }
}

TokenUsage usageFromJson(const QJsonObject &usage)
{
    TokenUsage result;
    result.promptTokens = usage.value(QString("prompt_tokens")).toInt(0);
    result.completionTokens = usage.value(QString("completion_tokens")).toInt(0);
    result.totalTokens = usage.value(QString("total_tokens")).toInt(0);

    // 缓存命中：DeepSeek 的 prompt_cache_hit_tokens 是别名，优先取；其次 OpenAI 的嵌套形态
    const QJsonValue cacheHit = usage.value(QString("prompt_cache_hit_tokens"));
    if (true == cacheHit.isDouble())
    {
        result.cachedTokens = cacheHit.toInt(0);
    }
    else
    {
        const QJsonObject promptDetails = usage.value(QString("prompt_tokens_details")).toObject();
        result.cachedTokens = promptDetails.value(QString("cached_tokens")).toInt(0);
    }

    const QJsonObject completionDetails =
        usage.value(QString("completion_tokens_details")).toObject();
    result.reasoningTokens = completionDetails.value(QString("reasoning_tokens")).toInt(0);

    return result;
}

} // namespace internal
} // namespace axon
