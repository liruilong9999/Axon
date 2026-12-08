# 02 协议适配与流式解析（OpenAI 兼容 / DeepSeek）

> 分册定位：定义 Axon 与"外部大模型服务"之间的全部契约——端口（Port）、线上字节（wire format）、增量解析（stream parsing）、错误映射与可测试性。
> 本册只描述**设计**，不含实现代码；签名片段用于冻结接口形状，最终以主文档 [`docs/design_zh.md`](../design_zh.md)（尤其 §12.4 裁决 R-1～R-14）与分册 [01-architecture](01-architecture_zh.md) 为准。
> 资料取样时间：2026-12-08，来源为 DeepSeek 官方 API 文档（见第十一章）。厂商字段会漂移，故默认值全部落在**配置**里，不硬编码进核心域。

---

## 一、范围与边界

| 归属 | 内容 |
| --- | --- |
| 本册负责 | `LlmProvider` 端口签名、OpenAI 兼容请求/响应、DeepSeek 预设默认值、SSE（Server-Sent Events，服务端发送事件）分帧（framing）与增量、`tool_calls` 聚合、`ErrorCode` 映射、重试边界、假 Provider / 假 Transport |
| 不负责（见分册） | `Client` / `Session` / `Request` 生命周期与公共 API 形状（[01](01-architecture_zh.md)）；工具注册、启用/禁用、安全策略与配置文件结构（[03](03-tools-config_zh.md)）；信号清单、线程与事件循环细节（[04](04-qt-async_zh.md)） |
| 硬约束 | 公开头文件只 include QtCore；QtNetwork（`QNetworkAccessManager`）只出现在 `.cpp` 与私有头；Qt 5.12+ / C++11；异常不穿透公共 API、无阻塞等待 |

**与 01 对齐的边界（已确认）**：

- 命名空间 `axon`；**公开可插拔点只有 `axon::LlmProvider`** 一个（公开纯虚端口，QtCore-only 头）。
- **"适配多种接口"的 v1 口径**：内置只有 **OpenAI 兼容族**（DeepSeek / OpenAI / vLLM / Ollama / 自建网关靠 `baseUrl` + `extraBody` 覆盖）；Anthropic、Gemini 等**其他接口通过实现 `LlmProvider` 接入**，库不为此预留抽象层（R-14/MIN-12、9.2）。
- `IHttpTransport` 是**内部端口**，只放 `src/adapter/net/` 私有头，仅仓库内测试可替换，**不进** `include/Axon/`、不对外承诺 ABI。
- OpenAI/DeepSeek 实现（SSE 解析、`tool_calls` 聚合、错误映射）全部在 `src/adapter/protocol/` 私有头中；文件命名按主文档 §11.1（R-13），本册不另起名字。
- 事件投递统一走 `QMetaObject::invokeMethod(..., Qt::QueuedConnection)`；一次请求终态唯一：`finished` XOR `failed` XOR `cancelled`。
- `ToolSpec` 唯一定义在 `Axon/Types.h`（R-1）；`Tool.h` 只放端口与执行相关类型，端口方法 `Tool::parametersSchema()` **保留**（只是字段名从 `parametersSchema` 改为 `parameters`）。

```mermaid
flowchart LR
    C["核心域<br/>Client / Session"] -->|"ChatRequest"| P["公开端口<br/>LlmProvider"]
    P -->|"事件（队列投递）"| C
    A["适配器<br/>src/adapter/protocol"] -.->|"实现"| P
    A -->|"HttpRequestSpec"| T["内部端口<br/>IHttpTransport<br/>src/adapter/net"]
    T --> Q["QtNetworkTransport<br/>（私有 .cpp）"]
    T --> F["FakeHttpTransport<br/>（仅测试）"]
    Q --> S["服务端<br/>POST /chat/completions"]
```

---

## 二、LlmProvider 端口

### 2.1 最小接口集

端口只表达四件事：**发起一次对话**、**交付增量事件**、**取消**、**错误**。重试、排队、工具执行、上下文压缩都不在端口里——那些属于核心域策略，塞进端口会让每个厂商适配器各写一遍。

```cpp
// include/Axon/Types.h —— 仅 QtCore（与主文档 §3.2 一致，值类型可拷贝、可跨线程）
namespace axon {

/// 消息角色
enum class MessageRole { System, User, Assistant, Tool };

/// 模型请求发起的一次工具调用
struct ToolCall {
    QString id;              ///< 调用 ID，回填 tool 消息时必须原样带回
    QString name;            ///< 函数名
    QString argumentsJson;   ///< 参数 JSON 文本，原样保存，解析层不求值
};

/// 工具定义（对应 OpenAI tools 字段；唯一定义在 Types.h，R-1）
struct ToolSpec {
    QString name;             ///< a-zA-Z0-9_-，≤128
    QString description;      ///< 功能描述
    QJsonObject parameters;   ///< JSON Schema 子集（空参数工具也必须是空对象，不省略）
};

/// 一条对话消息
struct ChatMessage {
    MessageRole role = MessageRole::User;
    QString content;              ///< 正文；assistant 可能为空（纯工具调用）
    QString reasoningContent;     ///< 思考链；带 tools 的历史必须回传
    QList<ToolCall> toolCalls;    ///< assistant 消息携带
    QString toolCallId;           ///< tool 消息携带，对应 ToolCall::id
};

/// 一次请求（由核心域组装，适配器只读）
struct ChatRequest {
    QString model;                 ///< 空则用 ProviderConfig::model
    QList<ChatMessage> messages;   ///< 至少一条
    QList<ToolSpec> tools;         ///< 空则请求体不带 tools
    bool stream = true;            ///< true = SSE；false = 一次性 JSON（R-2，由 RequestOptions.stream 赋值）
    int maxTokens = 0;             ///< 0 = 不发送，用服务端默认
    double temperature = -1.0;     ///< <0 = 不发送
    QJsonObject extraBody;         ///< 厂商扩展字段，原样并入请求体
};

/// 结束原因（已归一化，与厂商枚举解耦）
enum class FinishReason { Stop, Length, ToolCalls, ContentFilter,
                          InsufficientResource, Aborted, Unknown };

/// 用量；全部为 0 表示服务端未返回（不估算）
struct TokenUsage {
    int promptTokens = 0;      ///< 输入 token
    int completionTokens = 0;  ///< 输出 token
    int totalTokens = 0;       ///< 合计
    int cachedTokens = 0;      ///< prompt 命中缓存
    int reasoningTokens = 0;   ///< 思维链 token
};

} // namespace axon
```

**错误模型**：`axon::Error` 与 `enum class ErrorCode` 的**唯一定义在 [01 §3.4](01-architecture_zh.md)**（含 `fieldPath`、`httpStatus`、`retryAfterMs`、`retryable`，`code` 默认 `NoError`）。本册不重复定义，只规定两件事：

- 映射：线上/传输现象 → 具体 `ErrorCode`（7.1、7.2）。
- 填充：`fieldPath` 只在字段级配置错误时非空（如 `provider.baseUrl`）；`httpStatus` 取实际状态码（0 = 未拿到）；`retryAfterMs` 取 `Retry-After`；`detail` 放诊断细节（`error.type`、超时类别 `connect`/`idle`/`total`），一律脱敏截断；**02 产出的错误 `code` 必须非 `NoError`**。

```cpp
// include/Axon/LlmProvider.h —— 仅 QtCore
namespace axon {

/// 事件接收方：由核心域实现（Client 的 pimpl 内部类），与 Client 同线程
class ILlmSink : public QObject {
    Q_OBJECT
public:
    explicit ILlmSink(QObject *pParent = nullptr);

    virtual void onStreamStarted() = 0;                        ///< 已确认可解析的响应流开始（至多一次）
    virtual void onContentDelta(const QString &text) = 0;       ///< 正文增量（只发新增）
    virtual void onReasoningDelta(const QString &text) = 0;     ///< 思维链增量（可空实现）
    virtual void onToolCalls(const QList<ToolCall> &calls) = 0; ///< 聚合完成的工具调用（至多一次，早于终态）
    virtual void onFinished(FinishReason reason, const TokenUsage &usage) = 0; ///< 成功终态
    virtual void onError(const Error &error) = 0;               ///< 失败终态（不带正文，R-5）
    virtual void onCancelled() = 0;                             ///< 取消终态
};

/// 协议端口：不继承 QObject（避免 moc 依赖与 ABI 负担）
/// 端口基类纯虚、无数据成员，虚析构允许内联（R-13）；pimpl 类析构必须在 .cpp
class LlmProvider {
public:
    virtual ~LlmProvider() {}

    /// 发起一次请求，立即返回请求标识（0 表示被拒绝；原因由核心域据返回值报错，见 2.3）
    virtual quint64 sendChat(const ChatRequest &request, ILlmSink *pSink) = 0;

    /// 取消指定请求；立即返回，终态经 sink 的 onCancelled 送达
    virtual void cancel(quint64 requestId) = 0;
};

} // namespace axon
```

**事件契约（阶段 3 用测试锁死）**

1. 每次 `sendChat` 成功后，`pSink` 恰好收到**一个终态**：`onFinished` XOR `onError` XOR `onCancelled`，绝不双发、绝不漏发（对应 01 的 finished/failed/cancelled 互斥）。
2. `onStreamStarted` 至多一次；`onToolCalls` 至多一次，且一定早于终态。
3. `onContentDelta` / `onReasoningDelta` 只携带**新增**片段，绝不重发；空串不发事件。
4. 终态入队后，适配器不再向该 sink 入队任何事件。
5. **投递方式固定**：所有事件经 `QMetaObject::invokeMethod(pSink, lambda, Qt::QueuedConnection)` 投递到 Client 线程。即使适配器与 Client 同线程也排队，避免在 `readyRead` 栈帧里重入业务代码（例如用户在处理增量时调用 `cancel`）。
6. 投递以 **sink 作为 context object**（Qt 5.10+ 的 `invokeMethod(context, functor, type)` 重载）：sink 先于事件析构时，未投递事件被自动丢弃，不会回调野指针。这也是 `ILlmSink` 继承 `QObject` 的唯一理由。
7. **非流式语义（R-2 / MIN-09）**：`ChatRequest::stream == false` 时，适配器**不发 `onStreamStarted`**（没有流），在解析完整 JSON 后**恰好合成一次** `onContentDelta(全文)`，随后 `onFinished`；两者之间没有其他事件。核心域在 `RequestOptions.stream == false` 时**只把全文累加进 `Response`、不 emit 公开 `delta`**——解析路径同源，但对使用方表现为"一次性返回"。
8. `onError` 的 `Error` **不携带正文**（R-5）；部分结果由已发射的增量累加（5.4）。

### 2.2 同步/异步边界

| 环节 | 性质 | 说明 |
| --- | --- | --- |
| 请求体组装、SSE 分帧、JSON→事件转换 | 同步纯函数 | 无 IO、无状态、任意线程可调用；这是单元测试的主战场 |
| `sendChat` / `cancel` | 同步返回 + 异步结果 | 只做校验与登记，绝不阻塞；网络与定时器都在事件循环里 |
| 事件回调 | 异步（队列投递） | 由 socket 可读、定时器触发，经队列到 Client 线程 |
| 非流式请求 | 异步、一次性交付 | 一次 `onContentDelta(全文)` + `onFinished`；无中间增量 |
| 析构 | 同步 | 要求调用方先 `cancel` 且已收到终态；否则 provider 内部 `abort()` 后丢弃事件（见 2.3） |

明确不做：`waitForReadyRead`、嵌套事件循环、`QEventLoop::exec` 等待。库内任何调用都不允许阻塞调用方线程。

### 2.3 生命周期与线程亲和

- **线程亲和（thread affinity）**：provider 实例绑定**创建它的线程**；内部 `QNetworkAccessManager`、`QTimer`、socket 都在该线程创建。`ILlmSink` 必须与 Client 同线程（否则队列投递会落到别的线程）。
- **非线程安全**：同一实例上的 `sendChat` / `cancel` 必须在亲和线程调用。跨线程调用属**使用方误用**（R-7 / MIN-03）：Debug 下 `Q_ASSERT`；Release 下**返回 0 并记中文 warning，且不回调 sink**——错误从"契约违背"降级为"看似正常的业务错误"只会更难排查，跨线程回调还可能直接碰 QObject。核心域见到返回值 0 后自行以 `ConfigInvalid` 失败该请求。
- **并发**：一个实例可承载多个在途请求，以 `requestId` 区分；取消按 id 精确打击。
- **销毁顺序**：`~Client`（pimpl）先对所有在途请求 `cancel`，再销毁 sink，最后销毁 provider。provider 析构时若仍有在途请求，内部 `abort` 并**不再投递**任何事件。

```mermaid
sequenceDiagram
    autonumber
    participant U as "业务线程"
    participant C as "Client（核心域）"
    participant P as "LlmProvider 适配器"
    participant N as "QtNetwork（私有 .cpp）"
    participant S as "服务端"

    U->>C: 发起流式请求
    C->>P: sendChat(request, sink)
    P->>N: POST /chat/completions（stream=true）
    N->>S: HTTP 请求
    S-->>N: 200 + text/event-stream
    N-->>P: readyRead（任意字节切片）
    P->>P: 字节缓冲 + SSE 分帧
    P-)C: 队列投递 onStreamStarted
    loop 每个完整 data 帧
        P-)C: 队列投递 onContentDelta(增量)
    end
    P-)C: 队列投递 onToolCalls(聚合结果)（如有）
    S-->>N: data: [DONE]
    P-)C: 队列投递 onFinished(FinishReason, usage)
    C-->>U: finished 信号（见 04）
```

### 2.4 自定义厂商如何实现该端口

三步，不需要改核心域任何一行：

1. 继承 `LlmProvider`：`sendChat` 里把 `ChatRequest` 翻译成自家协议并异步发送；把响应翻译回 `onContentDelta` / `onToolCalls` / 终态；`cancel` 里中断在途连接。
2. 事件用 `QMetaObject::invokeMethod(sink, ..., Qt::QueuedConnection)` 投递到 Client 线程（照抄 2.1 第 5、6 条）。
3. 在组合根（Composition Root，即 example 的 `main.cpp`）里创建并注入 `Client::createWithProvider`。

允许自定义厂商内部用任何技术栈（QtNetwork、自研 socket、厂商 SDK、独立进程），只要满足：异步、队列投递、亲和线程、终态唯一、错误用 `Error` 表达。**两种流式语义都要处理**：`stream=false` 必须按 2.1 第 7 条合成一次增量；若厂商确实不支持流式，可在 `stream=true` 时回 `Error{UnsupportedFeature}`，但内置适配器两者都支持。

---

## 三、OpenAI 兼容协议

### 3.1 端点与鉴权

| 项 | 值 |
| --- | --- |
| 方法/路径 | `POST {baseUrl}/chat/completions` |
| 请求头 | `Content-Type: application/json`；`Authorization: Bearer <apiKey>`；`Accept: text/event-stream`（流式）或 `application/json`（非流式）；`User-Agent: Axon/<版本>` |
| 鉴权覆盖 | 若 `extraHeaders` 已含 `Authorization`（自建网关常用 `x-api-key`），以 `extraHeaders` 为准，不再拼 `Bearer`；`extraHeaders` **禁止**放密钥（03 §6.2 明示） |
| 重定向 | **v1 不跟随任何重定向**（避免 `Authorization` 跨主机泄漏）：显式设置 `ManualRedirectPolicy`（不依赖 Qt 默认值），3xx 一律按失败处理 → `BadRequest`，错误消息提示检查 `baseUrl`；"跟随安全重定向"列为后续可选（实现前不得声称支持） |
| 压缩 | 不手动设 `Accept-Encoding`，交给 Qt 透明解压；若自行设置则必须自行解压（本库不自行设置） |
| 传输 | Qt5 的 `QNetworkAccessManager` 走 HTTP/1.1（chunked 即满足 SSE），不使用 HTTP/2 |

### 3.2 请求体

只用**跨厂商安全子集**，厂商私有字段一律走 `extraBody` 透传：

```json
{
  "model": "deepseek-flash",
  "messages": [
    { "role": "system", "content": "你是桌面软件里的助手。" },
    { "role": "user", "content": "读一下 C:/work/a.txt 的大小" },
    { "role": "assistant", "content": null,
      "tool_calls": [{ "id": "call_0", "type": "function",
        "function": { "name": "fs_stat", "arguments": "{\"path\":\"C:/work/a.txt\"}" } }] },
    { "role": "tool", "tool_call_id": "call_0", "content": "{\"size\":1024}" }
  ],
  "tools": [{ "type": "function", "function": {
      "name": "fs_stat", "description": "查询文件大小",
      "parameters": { "type": "object", "properties": { "path": { "type": "string" } },
                      "required": ["path"] } } }],
  "tool_choice": "auto",
  "stream": true,
  "stream_options": { "include_usage": true },
  "temperature": 0.7,
  "max_tokens": 2048
}
```

组装规则（顺序即优先级，后者覆盖前者）：

1. 基础字段：`model`、`messages`、`stream`（取 `ChatRequest::stream`）。`stream=false` 时**不写** `stream_options`（DeepSeek 对"stream_options 无 stream"直接 400）。
2. 采样字段：仅当调用方给了有效值才写（`maxTokens > 0`、`temperature >= 0`）；不写即用服务端默认，**不替用户填 0.7 之类魔法值**。
3. `tools` 与 `tool_choice`：**`tools` 非空才写两者**；`tools` 为空时既不写 `tools` 也不写 `tool_choice`（OpenAI/DeepSeek 对"没有 tools 的 tool_choice"直接 400）。有 tools 时 `tool_choice` 默认显式写 `auto`，便于测试断言。
4. `extraBody`：核心域组装 `ChatRequest` 时已合并完成——先复制 `ProviderConfig::extraBody`（预设默认物化于此，如 `thinking`），再用 `RequestOptions::extraBody` 对**顶层键**浅覆盖（键名相同即覆盖，不做深合并：深合并的语义没人能猜准，且会掩盖配置错误，R-9）。适配器只把 `ChatRequest::extraBody` 原样并入请求体，不做二次合并、不区分厂商。

序列化约束：

- 全程 `QJsonObject` + `QJsonDocument::toJson(QJsonDocument::Compact)` 输出 `QByteArray`，**不拼字符串**，避免引号与中文转义错误。
- `messages` 中 `content` 为空的 assistant 消息写 `null` 而不是 `""`（部分网关把空串当有内容）。
- 组装阶段校验消息配对：`tool` 消息必须紧跟带 `tool_calls` 的 assistant 消息且 `tool_call_id` 一一配对，否则本地 `ConfigInvalid`，不发请求（省一次 400 往返）。
- 工具名只允许 `a-zA-Z0-9_-`、长度 ≤128（OpenAI 规范），不合规 → `ToolInvalidName`（与 03 注册期校验同码，见 6.1）。

### 3.3 响应体与 usage

非流式响应（`object = "chat.completion"`）：

```json
{
  "id": "chatcmpl-1",
  "object": "chat.completion",
  "created": 1730000000,
  "model": "deepseek-flash",
  "choices": [{
    "index": 0,
    "message": { "role": "assistant", "content": "1 KB。", "reasoning_content": null,
                 "tool_calls": null },
    "finish_reason": "stop"
  }],
  "usage": { "prompt_tokens": 120, "completion_tokens": 8, "total_tokens": 128,
             "prompt_cache_hit_tokens": 0, "prompt_cache_miss_tokens": 120,
             "completion_tokens_details": { "reasoning_tokens": 0 } }
}
```

usage 解析取并集并容错：`prompt_tokens`、`completion_tokens`、`total_tokens`、`prompt_tokens_details.cached_tokens`（等价 `prompt_cache_hit_tokens`）、`completion_tokens_details.reasoning_tokens`。字段缺失记 0，**不估算**、不做本地 tokenizer（估算误差比"未知"更误导）。

`finish_reason` 归一化：`stop→Stop`、`length→Length`、`tool_calls→ToolCalls`、`content_filter→ContentFilter`、`insufficient_system_resource→InsufficientResource`、`aborted→Aborted`、其他→`Unknown`。

该响应同时是**流式降级**的解析目标：`stream=true` 却收到 `application/json` 时按 3.3 + 2.1 第 7 条合成事件（5.3）。

### 3.4 baseUrl 规范化

`baseUrl` 的类型是 **`QString`**（R-9；JSON 原值，不引入 `QUrl` 进公开头），规范化与校验都在适配器内完成：

1. 去首尾空白；必须 `https://` 或 `http://`。明文 `http://` 只允许 `127.0.0.1` / `localhost` / `::1`，否则 `ConfigInvalidValue` + `fieldPath="provider.baseUrl"`（防止密钥明文外发）。
2. 去掉**末尾所有** `/`。
3. 若已以 `/chat/completions` 结尾，直接使用；否则拼 `/chat/completions`。
4. **不自动补 `/v1`**：DeepSeek 官方两种写法都接受，但 OpenAI 与多数网关必须带 `/v1`。猜错比报错更贵，把选择权留给配置，并在错误信息里提示"检查 baseUrl 是否需要 /v1"。

| 配置值 | 实际请求 |
| --- | --- |
| `https://api.deepseek.com` | `https://api.deepseek.com/chat/completions` |
| `https://api.deepseek.com/v1/` | `https://api.deepseek.com/v1/chat/completions` |
| `http://127.0.0.1:11434/v1` | `http://127.0.0.1:11434/v1/chat/completions` |
| `https://gw.example.com/chat/completions` | 原样使用 |

---

## 四、DeepSeek 默认值

### 4.1 默认值表（由库侧 `Config::deepSeekDefaults()` 提供）

默认值**不属于适配器**，由 01/03 的 `Config::deepSeekDefaults()` 一次性给出，物化为 `ProviderConfig`；适配器只读 `ProviderConfig`。这样厂商差异是**数据**，不是分支。字段全集见 [03 §6.2](03-tools-config_zh.md)，此处只列协议相关项。

| 配置项 | 默认值 | 依据/说明 |
| --- | --- | --- |
| `type` | `openai-compatible` | 无 `preset` 字段（R-9）；预设由 `deepSeekDefaults()` 物化 |
| `baseUrl` | `https://api.deepseek.com` | 官方 OpenAI 兼容入口（`/v1` 亦可，见 3.4）；类型 `QString` |
| `model` | `deepseek-flash` | 官方当前默认对话模型（另有 `deepseek-v4-pro`）；`deepseek-chat` 等旧名为历史别名，仍可用 |
| `apiKeyEnv` | `DEEPSEEK_API_KEY` | **仅用于错误提示**，库不读取（R-3、4.3） |
| `stream` | `ChatRequest::stream`，默认 `true` | 由 `RequestOptions.stream` 赋值；`false` 时一次性 JSON、不发公开 `delta`（R-2） |
| `stream_options.include_usage` | `true`（仅 `stream=true` 时写） | 否则部分网关不返回 usage |
| `max_tokens` | 不发送 | 服务端默认：非思考 8K，思考 64K（`reasoning_effort=max` 时 128K）；范围 1~384K |
| `temperature` | 不发送 | 服务端默认 1；**思考模式下不生效** |
| `extraBody` | `{"thinking":{"type":"disabled"}}` | 见 4.2 第 1 条；厂商私有字段只走这里；核心域以本值打底、`RequestOptions::extraBody` 顶层键覆盖（3.2、R-9） |
| `connectTimeoutMs` | 10000 | 到"拿到响应头"为止（适配器） |
| `requestTimeoutMs` | 0 | 0 = 不设总时长；非 0 时由**核心域**计时，覆盖含工具循环的整轮（7.3） |
| `streamIdleTimeoutMs` | 120000 | 流式无任何字节的空闲超时；任意字节（含 keep-alive 注释）都重置计时（适配器） |
| `cancelFallbackMs` | 30000 | 取消兜底：`cancel()` 后核心域等终态的时长，超时强制 `cancelled`（R-12）；适配器不消费 |
| `maxRetries` | 0 | 字段保留，但 **v1 不实现重试循环**（MIN-08、7.4） |
| 鉴权 | `Authorization: Bearer` | 空密钥 → 首次请求前本地 `ConfigMissingApiKey`，不发请求（R-3、4.3） |

> 模型名是**配置值**，不是协议常量。厂商改名只改 `deepSeekDefaults()` 一处，不动适配器与核心域。

### 4.2 兼容点与差异点

兼容（可直接复用 OpenAI 协议路径）：`POST /chat/completions`、`messages` 结构、`tools` / `tool_choice`、`stream` + `data: [DONE]`、`usage` 字段、`finish_reason` 枚举、`Authorization: Bearer`。

差异（本库必须显式处理，否则踩坑）：

| # | 差异 | 影响 | 本库处置 |
| --- | --- | --- | --- |
| 1 | **思考模式默认开启**，`reasoning_effort` 默认 `high`；`thinking` 对象可开关 | 不传任何字段时 DeepSeek 先输出思维链：延迟高、成本高、`content` 长时间为空 | `deepSeekDefaults()` 把 `thinking:{"type":"disabled"}` 放进默认 `extraBody`，保证"默认行为=OpenAI 行为"；要思考时改配置即可（一行）。属**有意的产品默认值**，非协议要求 |
| 2 | 思维链在 `reasoning_content`，与 `content` 同级 | OpenAI 无此字段；不理解就丢弃内容 | 端口有 `onReasoningDelta`；消息模型保留 `reasoningContent` |
| 3 | **带 `tools` 时历史必须回传 `reasoning_content`**，否则 400 | 思考模式 + 工具的第二次请求会莫名失败 | 回填 assistant 消息时原样带上 `reasoningContent`（为空则不发该键），见 6.5 |
| 4 | `thinking` 不支持 `temperature` / `presence_penalty` / `frequency_penalty` | 传了不报错但**不生效** | 默认不发这两个 penalty（DeepSeek 已标记 deprecated 且无效果）；`temperature` 只在调用方显式给出时才发 |
| 5 | `top_p` 按模型夹取（`deepseek-flash` 思考模式低于 0.95 按 0.95；非思考模式忽略） | 调参看似无效 | 不设默认值；在示例注释写明"DeepSeek 侧可能被忽略" |
| 6 | 思考模式不支持 `tool_choice: required` 与具名工具（返回 400） | 强约束工具调用失败 | **不做本地特判**：靠服务端 400 映射 `BadRequest`，错误消息原样呈现（已脱敏）。理由见 9.2——适配器保持厂商中立 |
| 7 | `stream_options` 与 `stream:true` 绑定，否则 400 | 非流式请求误带会失败 | 只在 `stream=true` 时写 `stream_options`（3.2 规则 1） |
| 8 | 流式最后一块的 `usage` 附在**最后一个内容块**上（无独立 usage-only 块） | 期待"单独 usage 帧"会丢统计 | 只认最后出现的非空 `usage`，同时兼容独立 usage 块（更通用的网关行为） |
| 9 | 长等待时流式下发 SSE 注释 `: keep-alive`，非流式下发空行；10 分钟未开始推理服务端断开 | 朴素解析器把注释当数据、把空行当错误 | 注释与空行一律忽略，且计入"活跃字节"以重置空闲超时（5.1、7.3） |
| 10 | 并发限速按账号（`deepseek-flash` 2500、`deepseek-v4-pro` 500），超限 429 | 多窗口并发出错 | 库不做全局队列；错误带 `retryAfterMs`，由上层调度（7.4） |
| 11 | 额外扩展：`safety_check`、`title`、`user_id`、`server_tool_calls`、`annotations`、联网工具 | 建模会拖垮端口 | v1 **不建模**，仅保留 `extraBody` 透传能力 |

### 4.3 密钥来源与脱敏

- **唯一载体是 `ProviderConfig`**（R-3）：`ProviderConfig::setApiKey()` / `apiKey()`，`toJson()` 打码；example 读环境变量后写入值对象，再 `Client::create(config)`。
- **`Client::setApiKey()` 仅作运行期覆盖**（首启无密钥、密钥轮换）：两个注入点指向同一密钥值，任一处非空即视为已配置；**库不读环境变量、不读文件、无全局单例**。
- **JSON 配置禁止写密钥**：只写 `apiKeyEnv`（变量名），库只用它拼可读错误提示。
- **空密钥**：首次请求前本地失败 `ConfigMissingApiKey`（不是 `ConfigInvalid`），**不发请求**；`message` 带上 `apiKeyEnv` 的变量名（"未设置 API Key，请设置环境变量 DEEPSEEK_API_KEY 或调用 setApiKey"）。放在首请求前而非 `Config::validate()`，是为了兼容"先建客户端、后弹框填密钥"的本地网关场景。
- **禁止落日志**（硬规则）：
  - 任何日志、错误消息、异常文本都不出现密钥原文或前 4 位；最多输出 `apiKey 已设置（长度 32）`。
  - 不打印请求头、不打印 `QNetworkRequest` 全量、响应原文最多保留 512 字节（错误体可能回显部分请求）。
  - 日志中 `baseUrl` 只打印 scheme + host + path（query 可能带租户 token，需抹除）。
  - `ProviderConfig::toJson()` 打码；调试输出走显式脱敏函数，不提供隐式 `qDebug()` 原值输出。

### 4.4 example 配置如何引用

配置文件由 example 维护（库不做文件查找），通过值对象传入。字段与 [03 §6.2](03-tools-config_zh.md) 同源，此处只截协议相关段：

```json
{
  "configVersion": 1,
  "provider": {
    "type": "openai-compatible",
    "baseUrl": "https://api.deepseek.com",
    "model": "deepseek-flash",
    "apiKeyEnv": "DEEPSEEK_API_KEY",
    "connectTimeoutMs": 10000,
    "requestTimeoutMs": 0,
    "streamIdleTimeoutMs": 120000,
    "cancelFallbackMs": 30000,
    "maxRetries": 0,
    "extraHeaders": {},
    "extraBody": { "thinking": { "type": "disabled" } }
  }
}
```

example 侧的引用顺序（在 `lib/Example/common/ExampleConfig.cpp` 实现，不在库里）：

1. 读 `config.json` → `Config::fromJson` 解析（失败给出中文错误并退出，不静默用默认值）。
2. `Config::deepSeekDefaults()` 打底，再用文件字段覆盖（**没有 `preset` 字段**，R-9）。
3. `const QByteArray key = qgetenv(config.provider.apiKeyEnv.toUtf8())`；非空则 `config.provider.setApiKey(QString::fromUtf8(key))`（或建好 Client 后 `setApiKey()`）。
4. `Client::create(config)`；需要自定义后端时用 `Client::createWithProvider(config, provider)`。

密钥**永不写进** `config.json`、不写进仓库、不写进 example 的默认值。

---

## 五、SSE 流式

### 5.1 分帧规则

`text/event-stream` 的帧以**空行**分隔，本库只消费 `data:` 行，其余按规范忽略：

| 行形态 | 处理 |
| --- | --- |
| `data: {...}` / `data:{...}` | 去掉 `data:` 与**一个**可选前导空格，剩余字节累加进当前帧 |
| 多条 `data:` 连续 | 用 `\n` 拼接（SSE 规范），再整体解析 JSON |
| `data: [DONE]` | 流正常结束哨兵；不当作 JSON 解析 |
| `: keep-alive` 或任意 `:` 开头 | 注释，忽略；但**计为活跃字节**（重置空闲超时） |
| 空行 | 帧分隔符：提交当前帧；连续空行不产生空事件 |
| `event:` / `id:` / `retry:` | v1 忽略（不建模事件类型） |
| 其他行（无字段名） | 忽略并记一次 debug 日志（不中断流） |
| 帧内 JSON 解析失败 | 记一次 warning，跳过该帧**继续**解析（单帧坏不杀流） |
| 未分帧缓冲或单个事件 > 1 MiB | `ParseError` + `abort`（R-4，见 5.2） |

### 5.2 字节缓冲与 UTF-8 边界

最容易写错的地方，规则写死：

1. **只用 `QByteArray` 缓冲**，把每次 `readyRead` 的字节 `append` 进成员缓冲。
2. **只在换行字节处切分**：`\n`（兼容 `\r\n`）。切出来的"行"仍是 `QByteArray`。
3. **绝不对不完整字节序列解码**：UTF-8 字符（1~4 字节）不会被 `\n` 打断，因此"按行切分后再 `QString::fromUtf8`"天然安全；反之若用 `QTextStream` 或对整块缓冲 `QString::fromUtf8`，中文/emoji 必然出现替换字符（U+FFFD）。
4. **JSON 用 `QJsonDocument::fromJson(QByteArray)`**，Qt 内部按 UTF-8 处理，不经过中间 `QString`。
5. **单层上限 1 MiB**（R-4）：**未分帧的累积缓冲**与**单个事件**都不得超过 1 MiB，超限 → `ParseError` 并 `abort`。定单层而非"帧上限 + 缓冲上限"两层，是因为单事件 >1 MiB 的模型输出没有真实场景（正文与工具参数都有更小的业务上限），两层上限只会让测试断言含糊。实现上只需在"追加后"和"提交帧前"各判一次同一常量。

```mermaid
flowchart TD
    A["readyRead 收到字节"] --> B["追加到字节缓冲"]
    B --> Z{"缓冲 > 1 MiB"}
    Z -->|"是"| Y["ParseError + abort"]
    Z -->|"否"| C{"缓冲中含换行"}
    C -->|"否"| D["保留缓冲，等待下一包"]
    C -->|"是"| E["切出一行（QByteArray）"]
    E --> F{"行以冒号开头"}
    F -->|"是"| G["注释：忽略，重置空闲计时"] --> C
    F -->|"否"| H{"以 data: 开头"}
    H -->|"否"| I["忽略该行（event/id/retry）"] --> C
    H -->|"是"| J{"内容是 [DONE]"}
    J -->|"是"| K["结束解析，等待收尾"]
    J -->|"否"| L["累加到当前帧数据"]
    L --> X{"帧数据 > 1 MiB"}
    X -->|"是"| Y
    X -->|"否"| C
    E --> M{"是空行"}
    M -->|"是"| N["提交当前帧：JSON 解析 → 事件"] --> C
```

### 5.3 增量 delta 与 finish_reason

流式块（`object = "chat.completion.chunk"`）的 `choices[0].delta`：

```json
{"id":"c1","object":"chat.completion.chunk","created":1730000000,"model":"deepseek-flash",
 "choices":[{"index":0,
   "delta":{"role":"assistant","content":"1 ","reasoning_content":null,
            "tool_calls":[{"index":0,"id":"call_0","type":"function",
                           "function":{"name":"fs_stat","arguments":"{\"pa"}}]},
   "finish_reason":null}]}
```

| delta 字段 | 处置 |
| --- | --- |
| `role` | 只在首块出现；记录到结果消息，**不发增量事件** |
| `content` | 非空则 `onContentDelta` |
| `reasoning_content` | 非空则 `onReasoningDelta`（预设默认关闭思考，通常为空） |
| `tool_calls[]` | 按 `index` 聚合（第六章），**不逐片上报** |
| `finish_reason` | 非空即记录；`tool_calls` 时触发聚合上报；`content_filter` / `insufficient_system_resource` / `aborted` 按"异常结束"处理（7.1） |
| `usage` | 只认最后一次出现的非空 `usage` |
| `choices` 为空数组 | 合法（部分网关的 usage-only 块），忽略 |
| `choices[0].index != 0` | 只处理 0；其他 index 记 warning 后忽略（本库不做 n>1） |

**流式与非流式同源，但对外层次不同（R-2 / MIN-09）**：

- 非流式（`stream=false`）：适配器解析完整 `chat.completion` 后，**恰好一次** `onContentDelta(全文)` + `onFinished`；核心域只累加、**不 emit 公开 `delta`**。
- 流式请求收到 `application/json`（网关不支持流式时常见）：走同一条降级路径——先解析完整响应再合成事件，**不报错**。此时 `ChatRequest::stream` 仍为 `true`，核心域照常 emit 合并后的 `delta`（调用方要的是流式接口，只是后端退化）。
- 两条路径共用同一个 JSON→事件转换函数，所以"非流式解析"没有第二套代码。

### 5.4 流结束、流中断与部分结果

收尾判定（`finished` 且无网络错误时）：

| 已见情况 | 判定 |
| --- | --- |
| 收到 `data: [DONE]` | 正常结束 → `onFinished` |
| 未见 `[DONE]`，但收到过非空 `finish_reason` | 视为正常结束（部分网关不发 `[DONE]`，宽容处理） |
| 二者皆无 | **流中断** → `onError(StreamInterrupted)`，`retryable=true` |
| 网络错误（连接重置、TLS 失败等） | `onError`（7.2），`retryable` 按错误类别 |
| 被 `cancel()` | `onCancelled()` |
| 空闲超时 | `onError(Timeout)`，`detail=idle` |
| 未分帧缓冲/单事件 > 1 MiB | `onError(ParseError)` + `abort` |

**请求生命周期状态（终态互斥，对应 01 的 finished / failed / cancelled）**

```mermaid
stateDiagram-v2
    [*] --> 已登记: sendChat 校验通过
    已登记 --> 连接中: 发起 HTTP 请求
    连接中 --> 流式解析: 200 且 text/event-stream
    连接中 --> 非流式解析: 200 且 application/json（降级）
    连接中 --> 终态失败: 非 200 / 网络错误
    流式解析 --> 流式解析: 完整 data 帧 → 增量事件
    流式解析 --> 工具聚合: finish_reason = tool_calls
    非流式解析 --> 终态成功: 一次性合成增量后收尾
    工具聚合 --> 终态成功: 聚合完成并上报
    流式解析 --> 终态成功: 收到 [DONE] 或 finish_reason 非空
    流式解析 --> 终态失败: 断流 / 超时 / 解析失败 / 超限
    连接中 --> 终态取消: cancel()
    流式解析 --> 终态取消: cancel()
    非流式解析 --> 终态取消: cancel()
    终态成功 --> [*]
    终态失败 --> [*]
    终态取消 --> [*]
```

**部分结果策略（R-5）**：`onError(const Error &)` **不携带正文**——`Error` 是错误描述值对象，塞正文会污染错误统计、日志与重试判断。因此：

- 部分结果 = 使用方（或核心域）**自己把已收到的 `delta` 拼起来**；适配器不缓存正文（避免双份内存）。
- `StreamInterrupted` 的 `message` 明确写"已收到部分内容，请以 delta 为准"，`detail` 放"距上次收到字节的毫秒数"（排查空闲断流必需）。
- 非流式请求失败时没有任何增量，部分结果为空（全有或全无）。
- 已产出增量后**绝不重试**（会重复内容），见 7.4。

---

## 六、工具调用

### 6.1 定义下发

`ToolSpec`（定义在 `Axon/Types.h`，R-1）→ `tools[]`，字段名与 OpenAI 一致（`type: "function"`、`function.name/description/parameters`）。约束：

- `name` 只允许 `a-zA-Z0-9_-`、长度 ≤128；组装阶段做二次校验，不合规 → `ToolInvalidName`（03 已在 `registerTool()` 先拒一次，两处都拦属纵深防御，同一条件复用同一码）。
- 同名工具只下发一次（03 的注册表保证唯一，协议层再兜一次断言）。
- `parameters` 必须是 JSON Schema 对象；空参数工具下发 `{"type":"object","properties":{}}`，**不省略**（省略与空对象在服务端行为不一致；03 注册期拒绝的是"默认构造的空 `QJsonObject`"即漏写 schema，显式的空 schema 合法）。
- 不启用 `strict`（Beta 需 `/beta` 路径且要求全部 `required` + `additionalProperties:false`，与"低侵入"冲突）；需要时由用户自行把 `baseUrl` 指向 `/beta` 并调整 schema。

### 6.2 流式 tool_calls 分片聚合

分片按 `index` **交错**到达，聚合器只依赖 `index`：

```
chunk1: tool_calls[0]{index:0, id:"call_a", function:{name:"fs_read", arguments:""}}
chunk2: tool_calls[0]{index:0, function:{arguments:"{\"path\":"}}
chunk3: tool_calls[1]{index:1, id:"call_b", function:{name:"os_info", arguments:""}}
chunk4: tool_calls[0]{index:0, function:{arguments:"\"C:/a.txt\"}"}}
chunk5: tool_calls[1]{index:1, function:{arguments:"{}"}}
```

规则：

1. 以 `index` 为键维护有序表（`QMap<int, ToolCall>`），首次出现取 `id` / `name`，此后只追加 `arguments` 字符串。
2. `id` 只信任首个非空值；后续分片又给 `id` 且不一致时记 warning 并保留首值（部分网关会重发）。
3. `arguments` 是**文本拼接**，不是对象合并——最容易踩的坑。
4. 触发上报：`finish_reason == tool_calls` 时一次性 `onToolCalls(按 index 升序)`；若流结束已有聚合结果但 `finish_reason` 缺失，也上报（宽容）。
5. 聚合结果校验：`id` 非空、`name` 非空；`arguments` 为空串时补 `{}`；`arguments` 不是合法 JSON **不在此层报错**——原样交给上层，由工具执行层以 `ToolInvalidArguments` 回填错误文本给模型（模型能自我纠正，比客户端崩掉好）。

### 6.3 结果回填与下一轮

```mermaid
sequenceDiagram
    autonumber
    participant C as "Client（核心域）"
    participant P as "LlmProvider"
    participant R as "工具注册表（03）"
    participant S as "服务端"

    C->>P: sendChat(第 1 轮，tools=[fs_read, os_info])
    P-)C: onToolCalls([call_a: fs_read, call_b: os_info])
    P-)C: onFinished(ToolCalls, usage1)
    par 并行执行（无依赖时）
        C->>R: 执行 fs_read(arguments)
        R-->>C: 结果文本 / 错误文本
    and
        C->>R: 执行 os_info(arguments)
        R-->>C: 结果文本 / 错误文本
    end
    C->>C: 追加 assistant 消息（content + reasoning_content + tool_calls）<br/>再按 index 顺序追加 tool 消息
    C->>P: sendChat(第 2 轮，历史 + tool 消息)
    P-)C: onContentDelta(...) / onFinished(Stop)
```

回填规则（协议侧只负责"怎么放"，不负责"执行"）：

- 先追加**一条** assistant 消息：`content`（可能为 null）、`reasoning_content`（有则带）、`tool_calls`（全部，按 index 升序）。
- 再为每个 `tool_call` 追加**一条** `role: "tool"` 消息，`tool_call_id` 与 `id` 严格配对，`content` 为工具结果文本（字符串化的 JSON 或纯文本）。
- **顺序必须与 assistant 消息里 `tool_calls` 的顺序一致**，中间不能插入其他消息；服务端会校验配对关系并拒绝重复 ID。
- 工具执行失败也要回填：`content` 写中文错误摘要（不含堆栈与密钥），模型据此换策略。**不要跳过**——少一条 tool 消息会导致 400。
- 是否继续下一轮由核心域判断（`finish_reason == ToolCalls` 且未超 `policy.maxToolRounds`），协议层只保证单轮正确。

### 6.4 并行工具调用

`deepseek-flash` 与主流 OpenAI 兼容网关都会一次返回多个 `tool_calls`。处置：

- 协议层：全部聚合并按 index 上报，**不**串行化、不裁剪。
- 执行层（03）：无依赖的调用并行执行（受 `tools.maxParallelCalls` 限制），有宿主确认钩子的逐个确认；**回填顺序仍按 index**，与完成顺序无关（保证历史确定性）。
- 不提供"分批执行"API：一次响应里的工具调用全部执行完再发下一轮，避免出现半轮历史。

### 6.5 思考模式 + 工具的强制回传

DeepSeek 明确要求：**请求携带 `tools` 时，历史中每轮 assistant 的 `reasoning_content` 必须回传，否则 400**（即使该轮没真正调用工具）。因此：

- `ChatMessage` 保留 `reasoningContent`（2.1）。
- 核心域构造历史时，assistant 消息的 `reasoningContent` **原样带回**；为空则不发该键；**请求不带 `tools` 时一概不发该键**（服务端只在该轮带工具时要求它，第三方网关会把未知消息字段当参数错误，见 P-17）。
- 预设默认关闭思考模式，这条路径只在用户显式开启时生效；测试用假数据覆盖"带 reasoning_content 的历史"往返（P-17）。

---

## 七、错误模型与重试

### 7.1 ErrorCode 映射表

`ErrorCode` 的**定义**见 [01 §3.4](01-architecture_zh.md)（数值不对外承诺，日志打名称）。本表只列协议/传输相关映射：

| ErrorCode | 触发场景 | `retryable` | 备注 |
| --- | --- | --- | --- |
| `ConfigMissingApiKey` | 首次请求前密钥为空 | false | 本地拦截，不发请求；`message` 带 `apiKeyEnv` 变量名（R-3） |
| `ConfigInvalidValue` | `baseUrl` scheme 非法、明文 http 指向非本机 | false | `fieldPath="provider.baseUrl"`（3.4） |
| `ConfigInvalid` | 线程误用、消息配对错误、请求体无法组装 | false | 本地拦截，不发请求（R-7） |
| `ToolInvalidName` | 工具名格式/长度不合规 | false | 与 03 注册期同码（6.1） |
| `AuthFailed` | HTTP 401 / 403 | false | 提示检查密钥 |
| `QuotaExceeded` | HTTP 402 | false | 提示余额 |
| `BadRequest` | HTTP 400 / 413 / 422；3xx（v1 不跟随重定向，提示检查 `baseUrl`，见 3.1） | false | 服务端参数问题（含"思考模式 + required"这类厂商约束），重试无意义 |
| `RateLimited` | HTTP 429 | true | 带 `retryAfterMs` |
| `ServerError` | HTTP 5xx（含 503 / 504） | true | |
| `NetworkError` | DNS 失败、连接被拒/重置、TLS 握手失败 | true | DNS/证书类通常不可恢复，仍标 true，由上层决定 |
| `Timeout` | 连接超时 / 空闲超时 / 总时长 | true | `detail` 标注 `connect` / `idle` / `total` |
| `ParseError` | 响应体非法 JSON、单帧/缓冲超 1 MiB、结构缺失（无 `choices`） | false | 网关版本不兼容 |
| `StreamInterrupted` | 流未 `[DONE]` 且无 `finish_reason` 就结束 | true | `message` 提示"以 delta 为准"；已产出增量则不重试 |
| `AbnormalFinish` | `finish_reason` 为 `content_filter` / `insufficient_system_resource` / `aborted` | false | 已生成内容仍在 delta 里，`Error` 不带正文 |

> 取消不在表中：走独立的 `onCancelled()` 终态（2.1）。工具执行类错误码（`ToolPathOutsideWorkspace`、`ToolTimeout` 等）由 03 产生，02 不重复定义。

### 7.2 映射规则

1. **先看传输层**：`QNetworkReply::error()` 非 `NoError` 时按 `NetworkError` / `Timeout` 归类，此时 HTTP 状态可能为 0。
2. **再看 HTTP 状态**：非 200 时**不解析 SSE**，读取完整响应体（上限 64 KB），尝试解析 OpenAI 风格错误：

```json
{"error": {"message": "Authentication Fails", "type": "authentication_error", "code": "invalid_api_key"}}
```

   - `Error::message` 取 `error.message` 的脱敏摘要；`Error::detail` 放原始 `error.type` / `error.code`（保留英文原值，供排查）。
   - `Error::httpStatus` 填实际状态码；状态码按 7.1 映射；未列出的 4xx 归 `BadRequest`，未列出的 5xx 归 `ServerError`。
   - `Retry-After` 头（秒数或 HTTP 日期两种格式）→ `Error::retryAfterMs`；解析失败记 warning 并保持 0。
3. **200 但内容异常**：`choices` 缺失或为空 → `ParseError`；`finish_reason` 异常 → `AbnormalFinish`。
4. **一帧坏不杀流**：单帧 JSON 解析失败只记 warning 跳过；连续 3 帧失败视为协议不兼容 → `ParseError` 并断开（防死循环刷日志）。
5. 所有错误都记中文日志，格式 `[Provider] 中文描述（code=StreamInterrupted, status=200）`，不含密钥、不含响应原文全文。
6. `Error::fieldPath` 只由**配置/字段级**校验填充（如 `provider.baseUrl`），传输与协议错误留空；`Error::code` 默认 `NoError`，适配器产出的错误必须显式赋值。

### 7.3 超时

| 超时 | 字段 | 默认 | 归属 | 计时方式 | 命中后 |
| --- | --- | --- | --- | --- | --- |
| 连接超时 | `connectTimeoutMs` | 10 s | 适配器 | `sendChat` 起至收到响应头 | `Timeout`（`detail=connect`），`abort` |
| 空闲超时 | `streamIdleTimeoutMs` | 120 s | 适配器 | 任意字节到达即重置（含 `: keep-alive` 注释） | `Timeout`（`detail=idle`），`abort` |
| 总时长 | `requestTimeoutMs` | 0（关闭） | **核心域** | 请求发出 → 终态，覆盖含工具循环的整轮 | `Timeout`（`detail=total`），核心域收口 |
| 取消兜底 | `cancelFallbackMs` | 30 s | **核心域** | `cancel()` 后等 provider 终态 | 强制 `cancelled()` + critical 日志（R-12） |

`requestTimeoutMs` 默认 0 是有意取舍：任何非 0 值都会腰斩长回答；DeepSeek 官方在 10 分钟未开始推理时会主动断开，客户端只需保证"连接不静默"。**适配器不得用 `requestTimeoutMs` 计时**——该字段只由核心域消费（归属见上表"归属"列）。

为什么不把空闲超时压到 30 s：

- 思考模式下首个 token 可能等待数分钟（`reasoning_effort=max` 尤甚），且 `: keep-alive` 注释是 DeepSeek 的行为，vLLM / Ollama / 自建反代多数不下发；30 s 会把合法长等待误判为断流，表现为"偶发流中断"，线上极难定位。
- 三个旋钮语义互不重叠：`connectTimeoutMs` 管连接、`streamIdleTimeoutMs` 管静默、`requestTimeoutMs` 管整轮上限，**不复用**彼此。

### 7.4 重试边界

**v1 不内置自动重试循环**（`maxRetries` 字段保留，但库不实现循环，R-14/MIN-08）。理由：重试与业务语义强相关（是否重复扣费、界面是否已渲染部分内容），塞进库会变成隐性行为，还会与"已收到增量绝不重试"的规则打架。

库只提供两样东西：

1. `Error::retryable` + `Error::retryAfterMs`（服务端 `Retry-After`）。
2. 文档化的建议策略（**不实现**），供使用方自行重试时参考：

| 规则 | 值 |
| --- | --- |
| 允许重试 | `RateLimited`、`ServerError`、`NetworkError`、`Timeout`（仅 `detail=connect`，等价于连接失败） |
| 禁止重试 | 其余全部；**任何已收到增量的请求**；已进入工具循环的回合（避免半轮历史） |
| 次数 | `maxRetries`（默认 0；建议上限 5） |
| 退避（backoff） | `500ms * 2^n` 递增、封顶 8 s，叠加 0~30% 随机抖动；服务端给 `retryAfterMs` 时以它为准 |
| 幂等前提（idempotent） | 重试复用同一 `ChatRequest`（纯值对象，天然幂等）；不复用旧 `requestId`，重试等于新建 Request |

一句话：**库负责把"能不能重试"讲清楚，要不要重试由调用方定。**

---

## 八、可测试性

目标：阶段 3 的测试**完全不联网**、可重复、毫秒级跑完。两层假实现，各自锁住一段契约。

### 8.1 假 Provider（`Tests/fake/FakeLlmProvider.*`）

直接实现 `LlmProvider` 端口，按脚本播放事件：

- 构造时给一段脚本：`[onStreamStarted, onContentDelta("你"), onContentDelta("好"), onToolCalls(...), onFinished(Stop, usage)]`；另提供"非流式脚本"（单次 `onContentDelta(全文)` + `onFinished`）与"永不终态"脚本。
- `sendChat` 用 `QMetaObject::invokeMethod(context=sink, Qt::QueuedConnection)` 逐条投递，模拟异步（sink 先析构时未投递事件由 Qt 丢弃）；可指定"某条事件后报错"或"永不终态"（测超时/取消兜底/析构）。
- 记录收到的 `ChatRequest` 快照，供断言"核心域组装的请求是否正确"（含 `stream` 标志与 `extraBody` 合并结果）。
- 用途：验证 Client / Session / 工具循环 / 取消 / 终态唯一性，与协议完全解耦。

### 8.2 假 Transport（`Tests/fake/FakeHttpTransport.*`）

实现**内部端口** `IHttpTransport`，把原始字节喂给适配器，锁住解析层：

```cpp
// src/adapter/net/IHttpTransport.h（内部头，不进 include/Axon/）
class IHttpSink {
public:
    virtual ~IHttpSink() {}
    virtual void onHeaders(int status, const QMap<QString, QString> &headers) = 0;
    virtual void onData(const QByteArray &chunk) = 0;
    virtual void onFinished(int networkError) = 0; // 0 = 正常
};

class IHttpTransport {
public:
    virtual ~IHttpTransport() {}
    virtual quint64 post(const HttpRequestSpec &spec, IHttpSink *pSink) = 0;
    virtual void abort(quint64 id) = 0;
};
```

`FakeHttpTransport` 的脚本能力（关键在"可控分片"）：

| 能力 | 用途 |
| --- | --- |
| 指定状态码 + 响应头 | 覆盖 200 / 401 / 429 / 500、`Retry-After`、`Content-Type: application/json`（流式降级） |
| 按任意字节偏移切分同一份 SSE 载荷 | 跨 TCP 包：1 字节、3 字节、整块；**专门切在 UTF-8 字符中间与 `data:` 中间** |
| 注入 `: keep-alive` 注释、空行、坏 JSON 帧 | 注释忽略、空行分隔、单帧容错 |
| 注入网络错误与"半途断流"（无 `[DONE]`） | `StreamInterrupted`，部分结果由已收 delta 体现 |
| 注入超限载荷（缓冲或单事件 > 1 MiB） | `ParseError` + `abort` |
| 记录 `spec`（URL / 头 / 体） | 断言请求体字段、鉴权头、baseUrl 拼接 |
| 记录 `abort` 调用 | 断言取消与超时确实断连 |
| 永不回调（静默） | 测空闲超时（配字段合法下限 `1000 ms`，见 7.3 与 `ProviderConfig::streamIdleTimeoutMs` 范围 1000–600000） |

### 8.3 测试清单（阶段 3 直接照抄）

| 编号 | 用例 | 断言要点 |
| --- | --- | --- |
| P-01 | 请求体组装 | `model/messages/tools/stream` 正确；未设的采样字段**不出现**；`stream=false` 时**不带** `stream_options` |
| P-02 | baseUrl 规范化（4 种写法） | 请求 URL 与 3.4 表一致；非法 scheme/远程明文 http → 适配器 `sendChat` 返回 0、**不发请求、不回调**，核心域以 `ConfigInvalidValue` + `fieldPath="provider.baseUrl"` 报错 |
| P-03 | 鉴权头 | 有 key → `Bearer`；`extraHeaders` 覆盖；无 key → 适配器 `sendChat` 返回 0、**不发请求、不回调**，核心域以 `ConfigMissingApiKey` 报错 |
| P-04 | 1 字节切片流 | 中文/emoji 不出现 U+FFFD；增量拼接等于原文 |
| P-05 | 注释与空行 | `: keep-alive` 不产生事件；连续空行不产生空 delta |
| P-06 | `[DONE]` 与 `finish_reason` 收尾 | 两种正常结束都只 `onFinished` 一次 |
| P-07 | 无 `[DONE]` 无 `finish_reason` 断流 | `StreamInterrupted`；`Error` 不带正文；`message` 提示以 delta 为准 |
| P-08 | tool_calls 交错分片 | 聚合结果 `id/name/arguments` 与预期一致，只上报一次 |
| P-09 | 并行 2 个工具调用 | 顺序按 index，数量正确 |
| P-10 | 429 + `Retry-After` | `RateLimited`、`retryAfterMs` 正确、`retryable=true` |
| P-11 | 401 错误体 | `AuthFailed`、message 来自 `error.message`、不含密钥 |
| P-12 | 流式请求收到 `application/json` | 降级为非流式，合成一次 delta + finished |
| P-13 | 取消 | `cancel` 后 `abort` 被调用，终态为 `onCancelled` 且仅一次 |
| P-14 | 空闲超时（1000 ms，字段合法下限） | `Timeout`（`detail=idle`），`abort` 被调用；`streamIdleTimeoutMs` 范围 1000–600000，故不取原稿 50 ms |
| P-15 | 非流式成功 | 适配器恰好一次 `onContentDelta(全文)` + `onFinished`；usage 全字段正确 |
| P-16 | 线程误用 | 跨线程 `sendChat` 返回 0、**无 sink 回调**、中文 warning；核心域报 `ConfigInvalid`。Debug 构建按 2.3 允许 `Q_ASSERT` 中止，测试在 Release 语义下断言 |
| P-17 | 思考模式 + tools 历史 | 请求体含 `reasoning_content`；不带 tools 时不发该键 |
| P-18 | 队列投递 | 事件在 `sendChat` 返回后才到；sink 析构后未投递事件不崩（context object 语义） |
| P-19 | 单层 1 MiB 上限 | 缓冲超限与单事件超限都 `ParseError` + `abort` |
| P-20 | `extraBody` 合并 | 预设 `thinking` 打底；用户同名键覆盖；非同名键并存 |

测试基础设施：QtTest（`QSignalSpy` 只用于核心域；解析层用 `QVERIFY` 直接断言事件序列），无真实 socket、无 `QNetworkAccessManager`。

---

## 九、风险与被否决方案

### 9.1 风险

| # | 风险 | 影响 | 缓解 |
| --- | --- | --- | --- |
| R1 | 厂商字段漂移（模型名、默认值、新扩展字段） | 预设默认值过时 | 默认值集中在 `Config::deepSeekDefaults()`，有测试断言请求体；模型名与私有字段全走配置 / `extraBody` |
| R2 | 思考模式默认开启的连带效应（成本、延迟、`reasoning_content` 400） | 用户"什么都没配就变慢变贵" | 默认 `extraBody` 显式关闭思考；带 tools 时强制回传 `reasoning_content`（P-17 锁死） |
| R3 | SSE 分帧 / UTF-8 截断 bug | 中文乱码、JSON 解析失败 | 字节缓冲 + 只在换行处解码 + 1 字节切片测试（P-04） |
| R4 | 重试造成内容重复 | 界面出现两段回答 | 有增量绝不重试（7.4 硬规则）；v1 不内置重试循环 |
| R5 | 密钥泄漏（日志 / 错误体回显 / 调试输出） | 安全事故 | 统一脱敏函数、不打印头、错误原文截断、`ProviderConfig::toJson()` 打码 |
| R6 | 429 / 并发限制 | 多窗口并发失败 | 错误带 `retryAfterMs`，库不内置队列，由上层调度 |
| R7 | 中间代理空闲断流 / 服务端 10 分钟未开始推理断开 | 长请求莫名中断 | 空闲超时（keep-alive 计活跃）+ `StreamInterrupted`；部分结果由已收 `delta` 累加（R-5） |
| R8 | baseUrl 写法不一致（`/v1`、末尾斜杠） | 404 | 规范化 + 显式不猜 `/v1` + 错误提示 |
| R9 | Qt5 QNAM 无 HTTP/2 | 个别只开 h2 的网关不兼容 | 文档写明；网关需支持 HTTP/1.1（SSE 场景普遍） |
| R10 | GUI 线程高频信号（逐 token） | 界面卡顿 | 04 负责合并 / 节流；协议层保证增量是"最小新增片段"，不做额外拼接 |
| R11 | 队列投递带来事件延迟与积压（长流 + 慢消费者） | 内存增长、界面滞后 | 队列投递按 sink 顺序消费；适配器不缓存正文；04 侧做批量合并；必要时以 `cancel` 截断 |
| R12 | 非流式与流式语义被混用（适配器合成 delta 后核心域又 emit） | 使用方在非流式请求里收到 `delta`，与文档不符 | R-2 双层约定：适配器合成、核心域按 `RequestOptions.stream` 决定是否 emit（P-15 锁死） |

### 9.2 被否决方案

| 方案 | 否决理由 | 边界 |
| --- | --- | --- |
| **多协议统一抽象层**（中间表示 IR / 协议 DSL / 能力矩阵） | 目前只有一类协议（OpenAI 兼容族）要适配；为不存在的 Anthropic/Gemini 造中间层是典型过度设计。隔离点已经存在——`LlmProvider` 端口 | 端口是唯一协议缝。非 OpenAI 协议将来**新增适配器**实现同一端口即可，不引入 IR；届时重新评审，不现在预留 |
| 同时适配 Anthropic Messages API 与 Responses API | DeepSeek 也支持，但 Axon 的默认场景是"OpenAI 兼容网关 + 自建网关"，两套协议 = 两倍解析与两倍测试 | 需要时按上条新增适配器；`/anthropic` 路径不作为 v1 目标（MIN-12） |
| 适配器内做厂商特判（如"思考模式 + required 直接拦截"） | 会让适配器重新长出厂商知识，破坏"预设=数据"的结构；服务端 400 的消息已经足够定位 | 厂商约束一律交给服务端 → `BadRequest` + 脱敏消息；仅保留与厂商无关的协议校验（配对、工具名） |
| 引入第三方 HTTP/SSE/JSON 库（libcurl、cpp-httplib、nlohmann） | Qt 已有 QNAM/QJson；引入会破坏"公开头文件仅 QtCore + 零第三方依赖"的集成前提 | 保持零第三方依赖；将来若必须，只在 `.cpp` 内部使用（pimpl 已隔离） |
| 同步阻塞 API（`waitForReadyRead` / 嵌套事件循环） | 在 GUI 线程必死；破坏异步模型 | 端口全异步，永不阻塞 |
| 库内自动重试循环（含"可选封装"） | 业务语义各异；有增量重试会重复内容；只要库里存在重试代码，就会被误以为默认开启 | 只给 `retryable` / `retryAfterMs`，`maxRetries` 字段保留但不实现循环（MIN-08） |
| 用 `QTextStream` / 逐包 `QString::fromUtf8` 解析流 | 必然在跨包 UTF-8 字符上产生 U+FFFD | 字节缓冲 + 行级解码（5.2） |
| 把 `QNetworkReply` / `QNetworkReply::NetworkError` 暴露到公开头 | 依赖 QtNetwork 头，违反"公开头文件仅 QtCore"，且 ABI 绑定 Qt 版本 | 端口用自有 `ErrorCode`；QtNetwork 只在 `.cpp` / 私有头 |
| 在库内读环境变量 / 配置文件 | 隐式全局状态，测试不可控，违背"配置由 example 维护并传入" | 库只收值对象；`apiKeyEnv` 仅供 example 使用与错误提示（R-3） |
| 库内本地 token 计数 / 上下文压缩估算 | 与服务端 tokenizer 有偏差，且压缩策略属 03/主文档 | 只用服务端 `usage`；未知记 0 |
| 为 DeepSeek 私有扩展（`title` / `safety_check` / `server_tool_calls` / 联网工具）建模 | 端口会被厂商细节污染 | 仅 `extraBody` 透传，v1 不建模 |
| `strict` 工具模式作为默认 | 需 `/beta` 路径 + 全部字段 required + `additionalProperties:false`，与低侵入冲突 | 默认关闭；用户可自行指向 `/beta` 并调整 schema |
| 把 `Error` 当正文载体（`failed` 携带部分结果） | 污染错误统计、日志与重试判断；正文与错误是两种语义 | `Error` 只描述错误；部分结果由 `delta` 累加（R-5） |

---

## 十、阶段 2 交接（协议适配范围）

文件命名与路径按主文档 §11.1（R-13），本册不另起名字。协议相关的 4 个公开头 + 协议 4 个私有实现 + 传输 2 个私有实现 + 2 个测试假件：

| 文件 | 性质 | 内容 |
| --- | --- | --- |
| `include/Axon/Types.h` | 公开 | 2.1 的值类型（含 `ToolSpec`，R-1）；仅 QtCore |
| `include/Axon/Error.h` | 公开 | `ErrorCode` + `Error`（01 拥有定义；02 只用不定义） |
| `include/Axon/LlmProvider.h` | 公开 | `ILlmSink`、`LlmProvider` |
| `include/Axon/ProviderConfig.h` | 公开 | `type`/`baseUrl`(QString)/`model`/`apiKey`(私有持有，`toJson` 打码)/超时/`maxRetries`/`extraHeaders`/`extraBody` |
| `src/adapter/protocol/OpenAiCompatibleProvider.*` | 私有 | 请求组装、响应/流解析、事件投递、取消、超时 |
| `src/adapter/protocol/SseParser.*` | 私有 | 5.1 / 5.2 的纯函数分帧器（含 1 MiB 上限，可独立单测） |
| `src/adapter/protocol/JsonCodec.*` | 私有 | JSON→事件、`messages`/`tools` 序列化、`content:null` 处理 |
| `src/adapter/protocol/ErrorMapper.*` | 私有 | 7.2 的 HTTP/网络/业务错误映射（含 `Retry-After` 解析） |
| `src/adapter/net/IHttpTransport.h` | 私有 | `IHttpTransport` / `IHttpSink`（8.2，内部端口） |
| `src/adapter/net/QtNetworkTransport.*` | 私有 | QNAM 实现，唯一 include QtNetwork 的地方 |
| `Tests/fake/FakeHttpTransport.*` | 测试 | 8.2 的可控分片 |
| `Tests/fake/FakeLlmProvider.*` | 测试 | 8.1 的脚本化端口 |

已按裁决关闭、不再有跨册未决项（R-1/R-2/R-3/R-4/R-5/R-7/R-9/R-13/R-14 均已在本册落地）：

- `ToolSpec` 归 `Types.h`，字段 `parameters`；`Tool::parametersSchema()` 端口方法保留。
- `ChatRequest::stream` 默认 `true`；非流式"适配器合成一次增量、核心域不发公开 delta"。
- SSE 单层 1 MiB。
- `failed(Error)` 不带正文。
- 密钥入口 = `ProviderConfig::setApiKey()` + `Client::setApiKey()` 覆盖；空密钥 `ConfigMissingApiKey`。
- 跨线程误用返回 0、不回调 sink，由核心域报 `ConfigInvalid`。
- 无 `preset` 字段，`type="openai-compatible"`，`baseUrl` 为 `QString`，补 `extraBody` / `cancelFallbackMs`。
- 私有文件命名、端口内联虚析构、pimpl 析构在 `.cpp`。

---

## 十一、引用

- DeepSeek API 文档：Chat Completions API <https://api-docs.deepseek.com/zh-cn/api/create-chat-completion/>
- DeepSeek API 文档：思考模式 <https://api-docs.deepseek.com/zh-cn/guides/thinking_mode/>
- DeepSeek API 文档：Tool Calls <https://api-docs.deepseek.com/zh-cn/guides/tool_calls/>
- DeepSeek API 文档：限速与隔离（含 keep-alive 说明） <https://api-docs.deepseek.com/zh-cn/quick_start/rate_limit/>
- DeepSeek API 文档：错误码 <https://api-docs.deepseek.com/zh-cn/quick_start/error_codes/>
- Server-Sent Events 规范（`text/event-stream` 分帧） <https://html.spec.whatwg.org/multipage/server-sent-events.html>
