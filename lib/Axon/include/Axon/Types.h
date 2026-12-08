/**
 * @file   Types.h
 * @brief  协议值类型（value types）：消息、工具定义、聊天请求与回合结果。
 *
 * 设计依据：docs/design_zh.md §3.1/§3.2、02 分册 §3、03 分册 §2/§3。
 *
 * 硬约束：
 * - 本头**只依赖 QtCore**（QString / QList / QJsonObject / QMetaType），不引入网络、
 *   文件、进程相关类型（AGENTS.md §9 关键不变量 1）。
 * - 本头所有类型都是**纯 header-only 值类型**：可拷贝、可按值跨线程传递；无虚函数、
 *   无 QObject、无 pimpl，因此**不需要导出宏**。需要 `AXON_EXPORT` 的是"含库内方法定义
 *   的值类型"（`Error`/`Config`/`ProviderConfig` 的方法在 `.cpp`，否则动态库模式缺符号）；
 *   判断依据是"有没有库内定义的成员函数"，不是"是不是值类型"。
 * - 本头不做任何 I/O，也不求值 JSON：JSON 字段名与线上协议的映射由协议适配器负责
 *   （02 分册），工具参数的 Schema 校验由工具执行层负责（03 分册）。
 *
 * 名字说明：`ToolSpec` 唯一定义在本头（工具定义与请求体共用），`Tool`/`ToolContext`
 * 等执行侧类型在 `Axon/Tool.h`（R-1 裁决，见主文档 §3.1 注）。
 */
#ifndef AXON_TYPES_H
#define AXON_TYPES_H

#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QMetaType>
#include <QtCore/QString>

namespace axon {

/*!
 * @brief 一条消息的角色（对应 OpenAI `messages[].role`）。
 *
 * 线程：普通枚举，可跨线程按值传递。
 */
enum class MessageRole
{
    System,    ///< 系统提示词（由 Session::appendSystemPrompt 或宿主自行拼装）
    User,      ///< 用户输入
    Assistant, ///< 模型输出；纯工具调用时正文可为空
    Tool       ///< 工具结果回填，必须带 toolCallId 与对应的 assistant 消息配对
};

/*!
 * @brief 模型在某一轮里发起的一次工具调用（对应 `tool_calls` 数组元素）。
 *
 * 值类型：可拷贝、可跨线程传递；`argumentsJson` 原样保存，本层不求值。
 */
struct ToolCall
{
    /// 调用 ID（服务端生成）；回填 tool 消息时必须原样带回，作为配对依据
    QString id;

    /// 函数名（工具名）；须与某个已注册工具同名，否则执行时返回 ToolNotFound
    QString name;

    /// 参数 JSON 文本（**字符串形态**，可能分片拼接而成）；解析与校验在工具执行层
    QString argumentsJson;
};

/*!
 * @brief 工具定义（对应 OpenAI `tools[].function`，即模型可见的能力声明）。
 *
 * 由 `Tool::name()/description()/parametersSchema()` 或内置工具生成，
 * 经 `ChatRequest::tools` 发给模型；本层不校验、不执行。
 */
struct ToolSpec
{
    /// 工具名：只允许 `a-zA-Z0-9_-`，长度 ≤128，全局唯一
    QString name;

    /// 给模型看的一句话功能说明（建议中文，写清"什么时候该用"）
    QString description;

    /// 参数的 JSON Schema 子集（对象形态）；无参工具也必须给出
    /// `{"type":"object","properties":{}}`，不得为空对象
    QJsonObject parameters;
};

/*!
 * @brief 一条聊天消息（请求与响应共用的消息模型）。
 *
 * 值类型：可拷贝、可跨线程传递。
 */
struct ChatMessage
{
    /// 角色；默认 User。程序化构造历史时通常显式赋值
    MessageRole role = MessageRole::User;

    /// 正文；assistant 可能为空（纯工具调用），tool 消息为工具结果文本
    QString content;

    /// 思维链（DeepSeek `reasoning_content`）；带 tools 的历史**必须**回传，
    /// 否则服务端可能返回 400（02 分册 §4.2 第 3 条）。为空时请求体不发该键
    QString reasoningContent;

    /// assistant 消息携带的工具调用请求；其余角色为空
    QList<ToolCall> toolCalls;

    /// tool 消息携带的调用 ID，对应 ToolCall::id；其余角色为空
    QString toolCallId;
};

/*!
 * @brief 一次聊天请求（核心域组装、协议适配器消费）。
 *
 * 组装规则：本对象由核心域从 `ProviderConfig` + `RequestOptions` + 会话历史组装，
 * 适配器**只消费**本对象，不再读配置（02 分册 §3.2）。值类型，可跨线程按值传递。
 */
struct ChatRequest
{
    /// 模型名；为空表示用 `ProviderConfig::model`
    QString model;

    /// 消息列表（至少一条；tool 消息必须与 assistant 的 toolCalls 一一配对）
    QList<ChatMessage> messages;

    /// 工具定义列表；为空时请求体不带 `tools` 字段
    QList<ToolSpec> tools;

    /// 是否流式：true = SSE 增量；false = 一次性 JSON，适配器内部合成一次全文增量
    /// 再由核心域只累加、不发射公开 delta 信号（R-2）。默认 true
    bool stream = true;

    /// 输出 token 上限；默认 0 表示不发送该字段（用服务端默认）
    int maxTokens = 0;

    /// 采样温度；默认 -1.0 表示不发送该字段（用服务端默认）
    double temperature = -1.0;

    /// 厂商扩展字段：核心域已合并完成（`ProviderConfig::extraBody` 打底，
    /// 再用 `RequestOptions::extraBody` 的顶层键浅覆盖），适配器只把它原样并入请求体。
    /// 默认空对象（R-9）
    QJsonObject extraBody;
};

/*!
 * @brief 回合结束原因（对应 `finish_reason`，已归一化为枚举）。
 *
 * 未知取值（含新增的厂商取值）归 Unknown，不视为错误；异常结束语义由
 * `AbnormalFinish` 错误码表达（02 分册 §3.3/§7.1）。
 */
enum class FinishReason
{
    Stop,                ///< 正常结束（`stop`）
    Length,              ///< 达到 max_tokens（`length`）
    ToolCalls,           ///< 模型要求调用工具（`tool_calls`）
    ContentFilter,       ///< 内容被安全过滤（`content_filter`）
    InsufficientResource,///< 系统资源不足（`insufficient_system_resource`）
    Aborted,             ///< 服务端中止（`aborted`）
    Unknown              ///< 未识别或缺省
};

/*!
 * @brief 一次回合的 token 用量（服务端未返回则各字段为 0，不估算）。
 *
 * 单位：token（不是字节）。值类型，可跨线程传递。
 */
struct TokenUsage
{
    /// 输入 token 数（`prompt_tokens`）；默认 0
    int promptTokens = 0;

    /// 输出 token 数（`completion_tokens`）；默认 0
    int completionTokens = 0;

    /// 合计 token 数（`total_tokens`）；默认 0
    int totalTokens = 0;

    /// 命中前缀缓存的输入 token 数（`prompt_cache_hit_tokens` 等）；默认 0
    int cachedTokens = 0;

    /// 思维链消耗的 token 数（`completion_tokens_details.reasoning_tokens`）；默认 0
    int reasoningTokens = 0;
};

/*!
 * @brief 一次请求回合的最终结果（`Request::finished(Response)` 的载荷）。
 *
 * 值类型：可拷贝、可跨线程传递；终态信号只携带它，不携带内部指针。
 */
struct Response
{
    /// assistant 最终消息（含正文、思维链与 toolCalls 聚合结果）
    ChatMessage message;

    /// token 用量；服务端未返回时各字段为 0
    TokenUsage usage;

    /// 回合结束原因；默认 Unknown
    FinishReason finishReason = FinishReason::Unknown;

    /// 本轮消耗的工具往返次数（诊断用）；默认 0，无工具调用时不增长
    int toolRounds = 0;
};

} // namespace axon

/*
 * 注册 Response 的元类型（metatype）。
 *
 * 说明：`Response` 会出现在公开信号的参数里；使用方把接收者放到其他线程时需要
 * 元类型已注册，否则队列连接会丢事件。库在 `Client::create` 内部还会统一调用
 * `qRegisterMetaType`（幂等），此处声明只是让使用方也能自行注册（04 分册 §1.6）。
 * 其余工具侧值类型的元类型声明在各自的公开头（`Axon/Tool.h`）。
 */
Q_DECLARE_METATYPE(axon::Response)

#endif // AXON_TYPES_H
