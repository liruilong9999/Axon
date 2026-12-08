# Axon 设计主文档

| 项 | 内容 |
| --- | --- |
| 文档 | Axon 主设计（阶段 1 汇总稿） |
| 版本 | 0.1 |
| 状态 | **已评审通过（阶段 1）**；本阶段只产出设计与文档，未写实现、**未编译验证** |
| 作者 | architect（架构与集成设计），汇总自四份分册 |
| 分册 | [01 架构与 API](design/01-architecture_zh.md)、[02 协议适配](design/02-protocol_zh.md)、[03 工具与配置](design/03-tools-config_zh.md)、[04 Qt 异步与线程](design/04-qt-async_zh.md) |
| 阅读顺序 | 本文第 1–6 章通读即可获得全貌；细节查分册；冲突裁决见第 12.3 节 |

> 本文是阶段 2 的开工依据：所有签名、默认值、规则以本文为准；分册提供推导过程与更细的边界讨论。若本文与分册冲突，以本文第 12.3 节的裁决为准，并回头修订分册。

---

## 1. 背景、目标与非目标

### 1.1 背景

存量 C++/Qt 软件（桌面工具、工业软件、内部系统）想接大模型，通常遇到三件事：

1. **改造代价**：现有代码是同步、事件驱动混排，引入网络库与异步框架容易伤筋动骨。
2. **后端绑定**：直接写死某家 HTTP 调用，换后端要改业务代码；协议细节（SSE、工具调用）散落各处。
3. **安全失控**：让模型读写文件、执行命令，缺少统一的开关、策略与审计。

Axon（轴突）的定位：**一个可独立接入的库**，把"接入 AI"收敛成"注入一份配置 + 连几个信号"，其余（协议、流式、工具执行、线程）由库承担。

### 1.2 设计目标

| 编号 | 目标 | 判据 |
| --- | --- | --- |
| G1 | 低侵入（Low-intrusion） | 存量工程只加 3 行 CMake、1 个配置加载函数、1 处 `create`、1 处 `send`；不要求改造消息循环或引入事件总线 |
| G2 | 六边形架构（Hexagonal Architecture）、低耦合 | 核心域零 I/O；换后端/加工具不改核心域；依赖规则可自动检查 |
| G3 | 多后端适配，**默认 DeepSeek**（OpenAI 兼容） | 默认预设可用；**v1 内置协议族仅为 OpenAI 兼容（DeepSeek 默认）**，其他接口通过实现 `LlmProvider` 接入（见 4.6、02 §9.2） |
| G4 | 内置工具且可启用/禁用 | 操作系统识别、文件读、文件写、Shell 执行；默认全关 |
| G5 | 配置由 example 维护、接口传入 | 库不读文件、不读环境变量、无全局配置、无单例 |
| G6 | 公开头文件只依赖 QtCore | 公开头零 QtNetwork/QProcess/QThread；可静态校验 |
| G7 | 实现细节尽量放 `.cpp` | pimpl + 私有头；公开面 13 个头 |
| G8 | 异步流式 + 异步事件 | 信号驱动、终态唯一、流式增量合并、工具异步执行 |

### 1.3 非目标（YAGNI）

- 不做模型训练/微调/向量检索（RAG）；不做多轮对话持久化（使用方自行序列化）。
- 不做 UI 控件、Markdown 渲染；不做 token 精确计数（用服务端 `usage`，未知记 0）。
- 不做工具沙箱（容器/VM）、不做协议自动协商/负载均衡、不做插件热插拔。
- 不提供阻塞式同步 API；不承诺 Qt6；不支持 qmake 双构建；不承诺跨主版本二进制兼容。

### 1.4 硬约束

| 编号 | 约束 |
| --- | --- |
| C1 | 目标 **Qt 5.12.6+、C++11**；避免 Qt6 已移除 API |
| C2 | 公开头仅 `#include <QtCore/...>`；`QtNetwork`、`QProcess`、`QThread`、`QTimer`、`QEventLoop` 只在 `.cpp`/私有头 |
| C3 | **无第三方依赖**（HTTP/SSE 用 QtNetwork，JSON 用 QtCore） |
| C4 | 公共 API 不抛异常；错误用 `axon::Error` 值对象/信号表达 |
| C5 | **当前无编译环境**：所有"可编译/可构建"结论一律标注"未编译验证"，不得声称构建通过 |
| C6 | 启用构建时的套件按 cpp-qt-style：VS 2026（MSVC v145）+ Qt 5.14.2 `msvc2017_64`；源码保持跨平台可编译 |

### 1.5 设计原则

- **依赖倒置**：核心域只认识端口，适配器实现端口；组合根是唯一 `new` 具体类的地方。
- **值对象优先**：配置、消息、错误、工具结果都是可拷贝值对象；跨线程只传值。
- **默认安全**：高风险能力默认关闭；失败即关闭（fail-closed）。
- **可测性是一等公民**：协议解析是纯函数；两层假件（假 Provider/假 Transport）离线可跑。

---

## 2. 总体架构

### 2.1 六边形分层

```mermaid
graph TD
    subgraph ROOT["组合根 Composition Root"]
        CR["DefaultComposition<br/>唯一 new 适配器的地方"]
    end
    subgraph CORE["核心域 Core Domain（零 I/O）"]
        CL["Client 用例编排"]
        SE["Session 对话状态"]
        RQ["Request 生命周期与终态"]
        TL["工具调用循环"]
        CC["上下文压缩"]
    end
    subgraph PORT["端口 Port"]
        LP["LlmProvider（公开）"]
        TP["Tool（公开）"]
        TR["IHttpTransport（内部）"]
    end
    subgraph ADAPTER["适配器 Adapter"]
        OA["OpenAiCompatibleProvider<br/>（DeepSeek 默认预设）"]
        NT["QtNetworkTransport"]
        BT["内置工具：os_info / file_read / file_write / shell_exec"]
        TH["工具线程池 QThreadPool"]
    end
    CR -->|构造并注入| CORE
    CR -->|构造并注入| ADAPTER
    CORE -->|调用| PORT
    ADAPTER -->|实现| PORT
    BT --> TH
```

### 2.2 模块职责

| 模块 | 位置（阶段 2 落地） | 职责 | 不负责 |
| --- | --- | --- | --- |
| 核心域 | `src/core/` | 会话、请求状态机、工具循环、上下文压缩、终态收口 | 任何 I/O、协议字段、线程原语 |
| 协议适配 | `src/adapter/protocol/` | 请求体组装、SSE 分帧与增量、`tool_calls` 聚合、错误码映射 | 工具执行、重试决策、UI |
| 传输适配 | `src/adapter/net/` | `QNetworkAccessManager`、流式读取、abort、TLS/网络错误识别 | 解析业务语义 |
| 工具适配 | `src/adapter/tools/` | 4 个内置工具、路径围栏、确认通道；**领域策略** `ToolPolicyImpl`/`ShellCommandGuard` 在 `src/internal/`（core 与 adapter 共用；`adapter/tools/ToolPolicyImpl.h` 仅测试契约转发头，R4） | 对话编排、模型调用 |
| 组合根 | `src/composition/` | 按 `Config` 构造 provider/transport，注入 `Client` | 业务策略 |
| 示例（应用级组合根） | `lib/Example/` | 读配置文件、合并环境变量、构造 `Config`、创建 `Client` | 库内部职责 |

### 2.3 依赖规则（可自动检查）

| 编号 | 规则 | 检查方式 |
| --- | --- | --- |
| R1 | 核心域 `src/core/**` 不得 include `QtNetwork`、`QProcess`、`QFile`、`QSettings`、`QThread` | 脚本扫描 CTest 用例 |
| R2 | 适配器之间不互相 include 私有头（协议适配器只认识 `IHttpTransport`） | 脚本扫描 |
| R3 | 公开头不得 include `src/**`；必须自包含 | 每个公开头单独编译一个 TU |
| R4 | `src/composition/` 是唯一允许 include 适配器私有头的目录 | 脚本扫描 |
| R5 | 公开头只允许 `QtCore` | 白名单扫描 + 只给 `Qt5::Core` 头路径编译 |

### 2.4 组合根与默认装配

```mermaid
graph LR
    CFG["Config（example 读文件+env 后构造）"] --> CR["DefaultComposition"]
    CR -->|new| PROV["OpenAiCompatibleProvider"]
    PROV -->|owns| TR["QtNetworkTransport"]
    CR -->|new| CLIENT["Client"]
    CLIENT -->|注入| PROV
    CLIENT -->|new| POOL["QThreadPool（惰性）"]
    CLIENT -->|new| REG["内部 ToolRegistry"]
    CLIENT -->|new| TOOLS["4 个内置工具（默认禁用）"]
```

- 使用方传自定义 `LlmProvider` 时，组合根改为注入该实例（所有权归使用方，必须比 `Client` 活得久）。
- 内置 provider/transport 由 `Client` 的 pimpl 拥有；`~Client` 先取消全部在途请求再销毁。

### 2.5 关键场景：一次带工具的流式对话

```mermaid
sequenceDiagram
    autonumber
    participant APP as 应用（主线程）
    participant CL as Client
    participant SE as Session
    participant RQ as Request
    participant PR as LlmProvider
    participant TE as 工具执行器

    APP->>CL: Client::create(config, parent, &error)
    APP->>SE: createSession()
    APP->>SE: send("总结这个目录里的日志")
    SE->>RQ: 创建 Request（父对象 Session）
    RQ->>PR: sendChat(ChatRequest, sink)
    RQ-->>APP: started()（经事件队列投递，send 栈内不发）
    loop 流式增量（16 ms 合并）
        PR-->>RQ: onContentDelta（队列投递）
        RQ-->>APP: delta(合并文本)
    end
    PR-->>RQ: onToolCalls([file_read])
    RQ-->>APP: toolCallStarted
    RQ->>TE: 提交工具（线程池）
    TE-->>RQ: ToolResult（回投 Client 线程）
    RQ-->>APP: toolCallFinished
    RQ->>PR: 第 2 轮 sendChat（带 tool 消息）
    PR-->>RQ: onFinished(Stop, usage)
    RQ-->>APP: finished(Response)
    RQ->>RQ: deleteLater()
```

---

## 3. 公共 API 草案

> 以下为签名级草案（含成员与 Doxygen 要点），**不实现**；阶段 2 以头文件为准。命名遵循 cpp-qt-style：类大驼峰、函数小驼峰、成员 `m_`/`m_p`、pimpl 指针因 `Q_DECLARE_PRIVATE` 保留 `d_ptr`。

### 3.1 公开头文件（13 个）

| 头文件 | 内容 |
| --- | --- |
| `Axon/Export.h` | `AXON_EXPORT` 导出宏 |
| `Axon/Version.h` | `AXON_VERSION`、`axon::version()` |
| `Axon/Types.h` | `MessageRole`、`ToolCall`、`ToolSpec`、`ChatMessage`、`ChatRequest`、`FinishReason`、`TokenUsage`、`Response` |
| `Axon/Error.h` | `ErrorCode`、`Error` |
| `Axon/ProviderConfig.h` | `ProviderConfig` |
| `Axon/Config.h` | `Config`、`ContextConfig`、`ToolsConfig`、`LoggingConfig`、`LogLevel` |
| `Axon/ToolPolicy.h` | `ToolPolicy`、`DangerousCommandPolicy` |
| `Axon/Tool.h` | `Tool`、`ToolContext`、`ToolResult`、`ToolCallInfo`、`ToolApprovalHandler`、`ToolApprovalReply` |
| `Axon/LlmProvider.h` | `LlmProvider`、`ILlmSink` |
| `Axon/Client.h` | `Client` |
| `Axon/Session.h` | `Session` |
| `Axon/Request.h` | `Request`、`RequestOptions`、`Request::State` |
| `Axon/Axon.h` | 汇总 include（便利头） |

> 头文件分组裁决（R-1/C-7）：`ToolSpec` 归 `Types.h`（`ChatRequest.tools` 用它，让协议类型自包含）；`ChatMessage`/`Response` 同归 `Types.h`；`ToolContext`/`ToolResult`/`ToolCallInfo`/`ToolApproval*` 归 `Tool.h`。04 §1.5 示例里的 `Message.h`/`Response.h`/`ToolContext.h` 仅示意，按本表落地。

> include 预算（N-02 裁决，跨分册统一）：每个公开头直接 include 的 Qt 模块头 **≤ 6 个**，按
> include-what-you-use 执行——只 include 真正用到的头，**不为凑数删必要 include**，也不堆砌无关头。
> 01 分册 §5.1 与本条一致；04 分册 §1.2 的旧"≤4"由异步分册维护者同步为 ≤6。

### 3.2 值类型

```cpp
// Axon/Types.h —— 仅 QtCore
namespace axon {

enum class MessageRole { System, User, Assistant, Tool };

/// 模型请求发起的一次工具调用
struct ToolCall {
    QString id;              ///< 调用 ID，回填 tool 消息时必须原样带回
    QString name;            ///< 函数名
    QString argumentsJson;   ///< 参数 JSON 文本，原样保存，解析层不求值
};

/// 工具定义（对应 OpenAI tools 字段）
struct ToolSpec {
    QString name;             ///< a-zA-Z0-9_-，≤128
    QString description;      ///< 功能描述
    QJsonObject parameters;   ///< JSON Schema 子集
};

struct ChatMessage {
    MessageRole role = MessageRole::User;
    QString content;              ///< 正文；assistant 可能为空（纯工具调用）
    QString reasoningContent;     ///< 思考链；带 tools 的历史必须回传
    QList<ToolCall> toolCalls;    ///< assistant 消息携带
    QString toolCallId;           ///< tool 消息携带，对应 ToolCall::id
};

struct ChatRequest {
    QString model;                 ///< 空则用 ProviderConfig::model
    QList<ChatMessage> messages;   ///< 至少一条
    QList<ToolSpec> tools;         ///< 空则请求体不带 tools
    bool stream = true;            ///< true = SSE 流式；false = 一次性 JSON（R-2）
    int maxTokens = 0;             ///< 0 = 不发送
    double temperature = -1.0;     ///< <0 = 不发送
    QJsonObject extraBody;         ///< 厂商扩展字段；核心域已合并（ProviderConfig.extraBody 打底 + RequestOptions.extraBody 顶层键覆盖），适配器只消费本字段
};

enum class FinishReason { Stop, Length, ToolCalls, ContentFilter,
                          InsufficientResource, Aborted, Unknown };

struct TokenUsage {
    int promptTokens = 0;      ///< 输入 token
    int completionTokens = 0;  ///< 输出 token
    int totalTokens = 0;       ///< 合计
    int cachedTokens = 0;      ///< 命中缓存
    int reasoningTokens = 0;   ///< 思维链 token
};

/// 一轮请求的最终结果
struct Response {
    ChatMessage message;              ///< assistant 最终消息（含正文与 toolCalls）
    TokenUsage usage;                 ///< 服务端未返回则全 0
    FinishReason finishReason = FinishReason::Unknown;
    int toolRounds = 0;               ///< 本轮消耗的工具往返次数（诊断用）
};

} // namespace axon
```

Doxygen 要点：每个 struct 一行 `@brief`；每个成员 `///<` 说明；枚举每个值 `///<` 语义；注明"值类型、可拷贝、可跨线程"。

### 3.3 错误模型

```cpp
// Axon/Error.h
namespace axon {

/// 错误码：由 01 统一分配，数值不对外承诺（日志/测试打名称）
enum class ErrorCode {
    NoError = 0,

    // 配置（字段级）
    ConfigUnsupportedVersion, ConfigInvalidType, ConfigInvalidValue, ConfigInvalidRange,
    ConfigMissingKey, ConfigInvalidWorkspaceRoot, ConfigUnknownProvider, ConfigMissingApiKey,
    ConfigInvalid,                 // 非字段级整体非法（线程误用、消息配对错误等）

    // 鉴权与请求
    AuthFailed, QuotaExceeded, BadRequest, RateLimited, ServerError,

    // 传输与协议
    NetworkError, Timeout, ParseError, StreamInterrupted, AbnormalFinish,

    // 工具
    ToolNotFound, ToolDisabled, ToolInvalidArguments, ToolPolicyDenied,
    ToolConfirmationDenied, ToolConfirmationTimeout,
    ToolPathInvalid, ToolPathOutsideWorkspace, ToolFileNotFound, ToolFileExists,
    ToolFileTooLarge, ToolEncodingUnsupported, ToolIoError, ToolTimeout,
    ToolCancelled, ToolExecutionFailed, ToolLoopExceeded,
    ToolAlreadyRegistered, ToolInvalidName,

    // 使用方与内部
    InvalidArgument, UnsupportedFeature, NotImplemented, InternalError
};

struct Error {
    ErrorCode code = ErrorCode::NoError;
    QString message;        ///< 面向人：中文、已脱敏，可直接展示
    QString detail;         ///< 面向诊断：服务端 error.type、异常文本等，已脱敏截断
    QString fieldPath;      ///< 字段级错误定位，如 tools.fileRead.maxBytes；其余为空
    int httpStatus = 0;     ///< 0 表示未拿到 HTTP 状态
    int retryAfterMs = 0;   ///< 服务端建议等待（Retry-After），0 表示未给出
    bool retryable = false; ///< 是否"值得重试"，不代表库会自动重试

    bool isError() const;      ///< code != NoError
    QString toString() const;  ///< "code|message|fieldPath"，供日志
};

} // namespace axon
```

规则：错误只有一个载体；异常不穿透（公共边界 `catch(...)` → `InternalError`）；取消不是错误（走独立终态）；`message` 不含密钥与完整响应体。

### 3.4 端口

**协议端口（02 权威）**

```cpp
// Axon/LlmProvider.h
namespace axon {

/// 事件接收方：核心域实现（Client pimpl 内部类），与 Client 同线程
class ILlmSink : public QObject {
    Q_OBJECT
public:
    explicit ILlmSink(QObject *pParent = nullptr);
    virtual void onStreamStarted() = 0;                        ///< 至多一次
    virtual void onContentDelta(const QString &text) = 0;      ///< 正文增量（只发新增）
    virtual void onReasoningDelta(const QString &text) = 0;    ///< 思维链增量（可空实现）
    virtual void onToolCalls(const QList<ToolCall> &calls) = 0;///< 至多一次，早于终态
    virtual void onFinished(FinishReason reason, const TokenUsage &usage) = 0;
    virtual void onError(const Error &error) = 0;
    virtual void onCancelled() = 0;
};

/// 协议端口：不继承 QObject（避免 moc 与 ABI 负担）
class LlmProvider {
public:
    virtual ~LlmProvider() {}

    /// 发起请求，立即返回 requestId（0 = 被拒绝，原因经 sink 报错）
    virtual quint64 sendChat(const ChatRequest &request, ILlmSink *pSink) = 0;

    /// 取消指定请求；立即返回，终态经 sink 的 onCancelled 送达
    virtual void cancel(quint64 requestId) = 0;
};

} // namespace axon
```

事件契约（阶段 3 用测试锁死）：
1. 每次 `sendChat` 成功后恰好一个终态：`onFinished` XOR `onError` XOR `onCancelled`。
2. `onStreamStarted`/`onToolCalls` 各至多一次，且早于终态。
3. 增量只携带新增片段，空串不发。
4. 终态入队后不再向该 sink 入队任何事件。
5. 所有事件经 `invokeMethod(sink, lambda, QueuedConnection)` 投递到 Client 线程（即使同线程也排队）。
6. 以 sink 为 context object：sink 先析构时未投递事件被丢弃（`ILlmSink` 继承 QObject 的唯一理由）。

**工具端口（03 权威）**

```cpp
// Axon/Tool.h
namespace axon {

class ToolContextPrivate;   ///< 私有实现（impl），定义在库内私有头，不进公开头

struct ToolResult {
    QString text;        ///< 给模型看的文本（回填为 tool 消息 content）
    QJsonObject meta;    ///< 元数据（耗时/字节数/是否截断），不发给模型
};

/// 执行上下文：协作式取消 + 只读配置快照（不可拷贝；析构在 .cpp 定义）
class ToolContext {
public:
    ToolContext();
    ~ToolContext();                        ///< 析构在 .cpp（QScopedPointer 需要完整类型）
    Q_DISABLE_COPY(ToolContext)

    bool isCancellationRequested() const;  ///< 长循环中周期性检查
    QString workspaceRoot() const;         ///< 围栏根目录（绝对规范化），未配置为空
    QString callId() const;                ///< 本次调用 ID
    QString requestId() const;             ///< 所属请求 ID
private:
    QScopedPointer<ToolContextPrivate> d_ptr;  ///< 实现细节不进公开头
};

/// 工具端口：宿主实现即可让模型调用自己的功能
class Tool {
public:
    virtual ~Tool() = default;
    virtual QString name() const = 0;                  ///< [A-Za-z0-9_-]+，全局唯一
    virtual QString description() const = 0;           ///< 给模型看的一句话
    virtual QJsonObject parametersSchema() const = 0;  ///< JSON Schema 子集

    /// 在工具线程中调用：允许阻塞，禁止碰 UI；
    /// @retval true 成功（result 已填充）；false 失败（error 已填充）
    /// 不得抛异常出界（异常由执行器兜底为 ToolExecutionFailed）
    virtual bool execute(const QJsonObject &arguments, ToolContext &context,
                         ToolResult *result, Error *error) = 0;
};

/// 一次工具调用的只读信息（确认场景）
struct ToolCallInfo {
    QString requestId;      ///< 所属请求
    QString callId;         ///< 本次调用
    QString toolName;       ///< 工具名
    QJsonObject arguments;  ///< 已通过 Schema 校验的参数
    QString reason;         ///< 需要确认的中文原因
};

/// 确认应答（避免 std::function 进入公开头，见 12.3 C-5）
class ToolApprovalReply {
public:
    virtual ~ToolApprovalReply() = default;
    virtual void complete(bool approved) = 0;  ///< 只调用一次；重复调用忽略
};

/// 宿主确认通道：由宿主实现并注册到 Client
class ToolApprovalHandler {
public:
    virtual ~ToolApprovalHandler() = default;
    /// 允许异步应答；reply 由**库创建并持有**：handler 不得 delete、不得保存裸指针。
    /// 未注册 handler 时"需确认"一律按拒绝处理（fail-closed）。
    virtual void requestApproval(const ToolCallInfo &call, ToolApprovalReply *reply) = 0;
};

} // namespace axon
```

确认应答的所有权（R-10）：库为每次待确认调用创建一个 `ToolApprovalReply` 并持有，仅把裸指针借给 handler；`complete(bool)` 只接受一次（原子置位，重复忽略），可从任意线程调用（内部 `invokeMethod` 回投 Client 线程）；在"应答完成 / 超过 `confirmationTimeoutMs` / 请求被取消"三种情况下由库 `deleteLater()` 释放，迟到的应答丢弃。Doxygen 必须写明"不拥有、不得删除、只调一次"。

### 3.5 门面：Client / Session / Request

```cpp
// Axon/Client.h
class AXON_EXPORT Client : public QObject {
    Q_OBJECT
    Q_DECLARE_PRIVATE(Client)
    Q_DISABLE_COPY(Client)
public:
    /// 创建客户端：校验配置、装配默认 provider。失败返回 nullptr 并填充 error。
    /// 线程亲和：属于调用线程，该线程必须有事件循环；创建后不支持 moveToThread。
    static Client *create(const Config &config, QObject *parent = nullptr,
                          Error *error = nullptr);
    /// 注入自定义协议实现（所有权归调用方，生命周期必须长于 Client）
    /// 命名区分于 create(config, parent, error)，避免 nullptr 实参造成重载歧义（R-14/MIN-04）
    static Client *createWithProvider(const Config &config, LlmProvider *provider,
                                     QObject *parent = nullptr, Error *error = nullptr);
    ~Client() override;

    Session *createSession(QObject *parent = nullptr);  ///< 默认父对象为 this
    const Config &config() const;

    // 工具管理（转发给内部注册表；不接管 Tool 所有权）
    bool registerTool(Tool *tool, Error *error = nullptr);
    bool unregisterTool(const QString &name, Error *error = nullptr);
    bool setToolEnabled(const QString &name, bool enabled);
    QList<ToolSpec> availableTools() const;   ///< 当前可用（已注册 + 已启用 + 未被配置排除，即将暴露给模型的集合）
    bool isToolBusy(const QString &name) const;

    // 安全与密钥
    void setToolApprovalHandler(ToolApprovalHandler *handler);  ///< 不持有所有权
    void setApiKey(const QString &apiKey);  ///< 首次运行无密钥、用户填写后继续的场景

signals:
    /// 只用于全局级错误（如运行期 provider 不可用）；请求级错误走 Request::failed
    void errorOccurred(const axon::Error &error);

private:
    explicit Client(QObject *parent);
    QScopedPointer<ClientPrivate> d_ptr;
};
```

> `availableTools()` 返回**当前可用集合**：已注册 + 已启用 + 未被 `tools.disabled` 排除，
> 且满足 `policy.allowedTools` 白名单（非空时只保留白名单内的工具）；它与即将发给模型的
> `tools` 字段一致。v1 **不新增** `registeredTools()`。宿主若需要"全量已注册列表"，
> 由宿主自己记录注册过的工具名，或按配置里的 `disabled` / `allowedTools` 推导（03 §4.2）。

```cpp
// Axon/Session.h
class AXON_EXPORT Session : public QObject {
    Q_OBJECT
    Q_DECLARE_PRIVATE(Session)
    Q_DISABLE_COPY(Session)
public:
    ~Session() override;   ///< 析构在 .cpp 定义（QScopedPointer 需要完整类型，R-13）
    QString id() const;
    QList<ChatMessage> messages() const;               ///< 便于宿主序列化/回放
    void setMessages(const QList<ChatMessage> &messages);
    void appendSystemPrompt(const QString &text);
    void clear();

    /// 发起一轮请求；Request 父对象为 this，终态后自动 deleteLater
    Request *send(const QString &userText, const RequestOptions &options = RequestOptions());
    Request *send(const ChatMessage &message, const RequestOptions &options = RequestOptions());
    void cancelAll();
private:
    // 只能由 Client::createSession 创建
};
```

```cpp
// Axon/Request.h
struct RequestOptions {
    bool stream = true;           ///< false 时只有终态，无 delta
    QString model;                ///< 覆盖 ProviderConfig::model
    double temperature = -1.0;    ///< <0 用服务端默认
    int maxTokens = 0;            ///< 0 不发送
    int totalTimeoutMs = -1;      ///< -1 用配置；0 关闭
    QStringList enabledTools;     ///< 空 = 用注册表的启用集合
    QJsonObject extraBody;        ///< 请求级厂商扩展字段；核心域组装时顶层键浅覆盖 ProviderConfig::extraBody
};

class AXON_EXPORT Request : public QObject {
    Q_OBJECT
    Q_DECLARE_PRIVATE(Request)
    Q_DISABLE_COPY(Request)
public:
    enum class State { Created, Running, Finished, Failed, Cancelled };  ///< 对外状态

    ~Request() override;     ///< 析构在 .cpp 定义（QScopedPointer 需要完整类型，R-13）
    QString id() const;
    State state() const;
    bool isActive() const;   ///< Created 或 Running
    void cancel();           ///< 同步置位取消标志、异步中断；取消中对外 State 仍为 Running（Cancelling 是内部过渡态），终态为 cancelled()

signals:
    void started();
    void delta(const QString &text);
    void toolCallStarted(const QString &callId, const QString &toolName);
    void toolCallFinished(const QString &callId, const axon::ToolResult &result,
                          const axon::Error &error);   ///< error.code==NoError 表示成功
    void toolApprovalRequested(const axon::ToolCallInfo &info);  ///< 只做展示，应答走 handler
    void finished(const axon::Response &response);
    void failed(const axon::Error &error);
    void cancelled();
};
```

### 3.6 Doxygen 注释要点（公开 API 全覆盖）

阶段 2 的头文件必须逐项带注释（中文 Doxygen），至少覆盖：

| 对象 | 必须写清 |
| --- | --- |
| 每个类/结构体 | `@brief` 一句话职责；线程亲和（属于哪个线程）；是否值类型（可拷贝/可跨线程） |
| 每个公开函数 | `@brief` 行为；`@param` 语义（尤其 `Error *` 出参：何时填充、调用方是否需要初始化）；`@return`；失败时的 `ErrorCode` |
| 每个信号 | 触发时机、次数上限（0..N/至多 1 次）、参数所有权（只传值）、是否终态 |
| 每个枚举值 | 一行语义；是否需要调用方处理 |
| 每个结构体成员 | `///<` 说明单位、默认值、取值范围、是否可空 |
| 生命周期相关的类 | 明确"谁创建、谁拥有、何时释放、能否删除"（如 `Request` 终态后自动 `deleteLater`） |
| 安全相关 | 默认值（如工具默认关闭）、fail-closed 行为、残余风险指针（链到 03 §9.1） |

### 3.7 生命周期与所有权

| 对象 | 创建者 | 默认父对象 | 所有权 | 释放 |
| --- | --- | --- | --- | --- |
| `Client` | `Client::create` | 传入的 parent | parent 或调用方 | 应用退出/显式删除 |
| `Session` | `Client::createSession` | `Client` | `Client` | 随 Client |
| `Request` | `Session::send` | `Session` | `Session`；终态后自动 `deleteLater` | 终态 + 一轮事件循环 |
| `Tool` | 宿主 | 宿主自定 | **宿主**（注册表不拥有） | 宿主注销后再销毁 |
| 自定义 `LlmProvider` | 宿主 | 宿主自定 | **宿主**（Client 不接管） | 必须长于 Client |
| 内置 provider/transport/线程池/注册表 | `Client` pimpl | 无 QObject 父 | `Client` | 随 Client |

铁律：L1 不迁移线程；L2 所有公开对象只能在 Client 线程使用（跨线程用 `invokeMethod` 回投）；L3 终态后不再发信号；L4 删除 Request 等价取消；L5 跨线程只传值。

### 3.8 最小使用片段

```cpp
axon::Error error;
axon::Config config = loadConfigFromFile("axon.json", &error);   // example 侧（读文件+env）
if (error.isError()) { qWarning() << error.toString(); return; }

axon::Client *client = axon::Client::create(config, this, &error);
if (nullptr == client) { qWarning() << error.toString(); return; }

client->setToolEnabled(QString("os_info"), true);                // 默认全关，显式启用

axon::Session *session = client->createSession();
axon::Request *request = session->send(QString("介绍一下这个项目"));
// started 经事件队列投递（R-6），此处 connect 不会丢；调用方无需提前连接
connect(request, &axon::Request::delta,  this, [](const QString &text) { /* 追加到界面 */ });
connect(request, &axon::Request::finished, this, [](const axon::Response &r) { /* 收尾 */ });
connect(request, &axon::Request::failed,  this, [](const axon::Error &e) { /* 展示 e.message */ });
connect(request, &axon::Request::cancelled, this, [] { /* 恢复按钮状态 */ });
```

---

## 4. 协议适配与默认 DeepSeek

### 4.1 OpenAI 兼容请求/响应

- `POST {baseUrl}/chat/completions`，`Authorization: Bearer <apiKey>`（`extraHeaders` 显式给了鉴权头则以其为准）。
- 请求体只用跨厂商安全子集：`model`、`messages`、`tools`、`tool_choice=auto`、`stream`、`max_tokens`（0 不发）、`temperature`（<0 不发）；`stream=true` 时附 `stream_options.include_usage=true`。厂商私有字段一律走 `extraBody`：核心域组装 `ChatRequest` 时先复制 `ProviderConfig::extraBody`（预设默认已物化其中），再用 `RequestOptions::extraBody` 的顶层键浅覆盖（R-9）；适配器只消费 `ChatRequest::extraBody`，不再自行合并。
- 流式与否由 `ChatRequest::stream` 表达（R-2）：`true` 走 SSE；`false` 走一次性 JSON（适配器内部仍合成一次 `onContentDelta(全文)` 以复用解析路径），公开 `delta` 只由 `RequestOptions.stream=true` 时发射。
- `baseUrl` 规范化：不猜 `/v1`，末尾斜杠去掉；显式重定向策略；不手动设 `Accept-Encoding`。
- 响应：正文/思维链/`tool_calls`/`usage`/`finish_reason` 归一化为端口事件；未知字段忽略（向前兼容）。

### 4.2 DeepSeek 预设（`Config::deepSeekDefaults()`）

| 项 | 默认值 | 说明 |
| --- | --- | --- |
| `baseUrl` | `https://api.deepseek.com` | 可被配置覆盖 |
| `model` | **`deepseek-flash`** | 官方当前默认对话模型；`deepseek-v4-pro` 可配置；`deepseek-chat` 等旧名是历史别名，仍可用 |
| `apiKeyEnv` | `DEEPSEEK_API_KEY` | 只是变量名提示，库不读环境变量 |
| `extraBody` | `{"thinking":{"type":"disabled"}}` | 保证"默认行为 = OpenAI 行为"；要思考链时改配置 |
| 连接/空闲/总时长 | 10 s / 120 s / 0（关闭） | 思考模式首 token 可能等数分钟，空闲超时不得取小值 |
| `maxRetries` | 0 | 默认不重试 |
| 鉴权 | `Authorization: Bearer` | 空密钥 → 首次请求前本地 `ConfigMissingApiKey`，不发请求（R-3） |

DeepSeek 差异点由**数据 + 适配器规则**处理，不做厂商分支：思考模式默认关闭（`extraBody`）；`reasoning_content` 独立回传并在带 tools 的历史中回传；`tool_choice: required` 等厂商约束靠服务端 400 → `BadRequest`；`stream_options` 只与 `stream=true` 同用；`: keep-alive` 注释忽略但重置空闲计时；最后内容块附带的 `usage` 只认最后一次非空值。

**模型名是配置值，不是协议常量**：厂商改名只改 `deepSeekDefaults()` 一处，文档注明"以官方当前模型名为准"。

### 4.3 SSE 流式解析

```mermaid
flowchart LR
    A["readyRead（任意字节边界）"] --> B["QByteArray 字节缓冲"]
    B --> C["按空行切事件<br/>兼容 \\n\\n 与 \\r\\n\\r\\n"]
    C --> D["data: 行 → JSON"]
    D --> E["增量：content / reasoning_content / tool_calls 分片"]
    E --> F["invokeMethod 队列投递<br/>（context = ILlmSink）"]
    F --> G["核心域合并缓冲<br/>16 ms / 8 KiB"]
    G --> H["emit delta"]
    D --> I["[DONE] 或 finish_reason"]
    I --> J["flush → finished"]
```

规则：按字节缓冲、只在完整 JSON 上 `QString::fromUtf8`（避免半个汉字被截断成 U+FFFD）；忽略注释行与空行但重置空闲超时；`data:` 多行按规范拼接；单帧坏只记 warning 跳过，连续 3 帧失败 → `ParseError` 终态；**单层上限 1 MiB**（未分帧缓冲与单个事件同值，超限 `ParseError` + abort，R-4）。

### 4.4 工具调用聚合

以 `index` 为键维护有序表：首次出现取 `id`/`name`，之后只追加 `arguments` 字符串；聚合完成在 `finish_reason == tool_calls` 或 `[DONE]` 时一次性上报（`onToolCalls` 至多一次）；解析失败按 `ToolInvalidArguments` 回填，不让整轮崩掉；多个调用按原顺序回填。

### 4.5 错误映射与重试

| 场景 | `ErrorCode` | `retryable` |
| --- | --- | --- |
| 本地配置非法（字段/版本/围栏） | 字段级 `Config*` 或 `ConfigInvalid` | false |
| 空密钥（首次请求前） | `ConfigMissingApiKey` | false |
| 线程误用（跨线程调用公开 API） | `ConfigInvalid`（R-7） | false |
| 消息配对错误（tool 消息缺 toolCallId 等） | `ConfigInvalid` | false |
| HTTP 401/403 | `AuthFailed` | false |
| HTTP 402 | `QuotaExceeded` | false |
| HTTP 400/413/422 | `BadRequest` | false |
| HTTP 429 | `RateLimited`（带 `retryAfterMs`） | true |
| HTTP 5xx | `ServerError` | true |
| DNS/连接/TLS | `NetworkError` | true |
| 连接/空闲/总时长超时 | `Timeout`（`detail` 标注 connect/idle/total） | true |
| 非法 JSON/结构缺失/帧超限 | `ParseError` | false |
| 流未 `[DONE]` 无 `finish_reason` 即断 | `StreamInterrupted` | true |
| `content_filter`/`insufficient_system_resource`/`aborted` | `AbnormalFinish` | false |
| 调用方取消 | ——（独立终态 `cancelled()`） | —— |

**v1 不内置自动重试**（`maxRetries=0`，字段保留但库不实现重试循环，R-14/MIN-08）：重试与业务语义强相关（是否重复扣费、界面是否已渲染部分内容）。库只提供 `retryable` + `retryAfterMs`；使用方自行决定是否重试，**已收到增量的请求绝不重试**（重试需新建 Request）。若将来内置，规则为：只重试幂等失败（连接失败、429、5xx），退避 `500ms * 2^n` 上限 8 s + 抖动，服务端给 `retryAfterMs` 时以它为准，且默认关闭。

### 4.6 可替换性

换后端 = 实现 `LlmProvider`（`sendChat`/`cancel`）+ 在组合根注入，不改核心域。测试用 `FakeLlmProvider`（以 sink 为 context object 的 `QueuedConnection` 逐条投递，sink 先析构时未投递事件由 Qt 丢弃，可模拟"永不终态"）与 `FakeHttpTransport`（可控分片喂原始字节，锁住解析层）。

---

## 5. 工具系统

### 5.1 内置工具（4 个，默认全关）

| 工具 | 用途 | 默认 | 风险 | 关键参数 |
| --- | --- | --- | --- | --- |
| `os_info` | 操作系统/架构/版本/路径分隔符/临时目录 | 关闭 | 低 | 无（空 Schema） |
| `file_read` | 读取围栏内文本文件（UTF-8） | 关闭 | 低-中 | `path`、`maxBytes` |
| `file_write` | 围栏内写 UTF-8 文本（QSaveFile 原子写） | 关闭 | 高 | `path`、`content` |
| `shell_exec` | 围栏内执行一条命令 | 关闭 | 极高 | `command`、`cwd` |

不做：列目录、读环境变量、进程管理、HTTP 请求、剪贴板/截图、按行编辑。工具数量本身就是攻击面。

### 5.2 注册、开关与执行

- `Client::registerTool/unregisterTool/setToolEnabled/availableTools/isToolBusy`；注册表不拥有 `Tool`，重名 → `ToolAlreadyRegistered`，`axon.` 为保留前缀。
- **线程亲和（R-7）**：上述工具方法与 `setApiKey`/`setToolApprovalHandler` 只能在 Client 线程调用；跨线程 = 使用方误用（Debug 断言，Release 返回 `false`/空并记 warning），错误码 `ConfigInvalid`。
- **禁用工具不进入请求的 `tools` 字段**（模型看不到它），执行前再校验一次（模型幻觉出禁用工具名 → `ToolDisabled`，回填错误消息）。
- 工具端口**同步**执行（工具线程内允许阻塞）；线程池、并发上限、超时、取消、异常兜底全部集中在执行器。
- 工具循环由核心域驱动：`maxToolRounds` 默认 5，用尽 → `ToolLoopExceeded`；回填顺序 = 模型返回顺序；同一工具实例不并发。
- 取消是协作式：`ToolContext::isCancellationRequested()`，工具在检查点退出；取消计为 `ToolCancelled`。

### 5.3 安全边界

| 机制 | 规则 |
| --- | --- |
| 工作目录围栏 | `workspaceRoot` 必填且为存在的绝对目录；路径 canonical 后越界 → `ToolPathOutsideWorkspace`；拒绝符号链接逃逸；围栏为空 → 文件/Shell 工具不可用（fail-closed，启动告警） |
| 大小与编码 | 读默认 256 KiB、写默认 1 MiB（可配上限）；非 UTF-8 → `ToolEncodingUnsupported`；超限截断带标记 |
| Shell | **单一 `command` 字符串经系统 shell 执行**（Windows `cmd.exe /c`、Unix `/bin/sh -c`；不提供 program+args，R-8）；超时默认 30 s 杀进程树；stdout/stderr 各默认 64 KiB；**环境变量不继承宿主**，只透传白名单（防 `DEEPSEEK_API_KEY` 泄漏） |
| 危险命令 | 默认 `deny`：递归删除、磁盘/分区、关机重启、远程脚本执行、账户/权限、服务/计划任务、注册表、下载器、越界重定向；`ask` 档转宿主确认 |
| 宿主确认 | `ToolApprovalHandler` + `ToolApprovalReply`（`ask` 或"每次写/每次 Shell"配置）；未注册 handler → 立即拒绝；超时 30 s → `ToolConfirmationTimeout`；应答只处理一次，reply 由库释放（R-10） |
| 日志脱敏 | 不打印密钥、不打印工具参数原文（默认）、不打印绝对路径（默认）、URL 只打 scheme+host+path |
| 残余风险 | **不是沙箱**：围栏是逻辑路径检查，宿主进程权限即上限；黑名单不可穷尽；进程树终止可能不完整。文档显著声明，不承诺"安全" |

---

## 6. 配置

### 6.1 归属

| 环节 | 归属 |
| --- | --- |
| 文件位置/格式/读取、环境变量合并、密钥来源 | **example**（`lib/Example/common/ExampleConfig.cpp`） |
| JSON → `Config` 纯值转换、默认值、校验、版本兼容、未知字段告警 | **库**（`Config::fromJson`/`validate`，零 I/O） |
| 运行时参数消费 | 库内部（组合根按 `Config` 装配） |

### 6.2 结构

```cpp
struct Config {
    ProviderConfig provider;   ///< 后端：type/baseUrl/model/超时/重试/extraHeaders/extraBody；apiKey 经 setApiKey()
    ContextConfig  context;    ///< 压缩阈值、保留条数、策略
    ToolsConfig    tools;      ///< 围栏、并发、各工具开关与上限
    ToolPolicy     policy;     ///< 危险命令档位、确认开关、maxToolRounds、白名单
    LoggingConfig  logging;    ///< 级别与脱敏开关

    static Config deepSeekDefaults();                       ///< 默认预设（DeepSeek）
    static bool fromJson(const QJsonObject &json, Config *out,
                         Error *error, QStringList *warnings);
    bool validate(Error *error, QStringList *warnings) const;
    QJsonObject toJson() const;                             ///< 诊断用，apiKey 打码
};
```

默认值摘要（字段全集见 [03 §6.2](design/03-tools-config_zh.md)）：`provider.baseUrl="https://api.deepseek.com"`（QString，R-9）、`model="deepseek-flash"`、`type="openai-compatible"`（无 `preset` 字段）、`extraBody={"thinking":{"type":"disabled"}}`、`connectTimeoutMs=10000`、`streamIdleTimeoutMs=120000`、`requestTimeoutMs=0`、`cancelFallbackMs=30000`、`maxRetries=0`；`context.compressThresholdTokens=24576`、`keepRecentMessages=8`、`compressStrategy=drop-oldest`；`tools.workspaceRoot=""`、`maxParallelCalls=1`、`disabled=[]`；`policy.dangerousCommandPolicy=deny`、`confirmationTimeoutMs=30000`、`maxToolRounds=5`；`logging.level=info`、`logToolArguments=false`、`logAbsolutePaths=false`。

### 6.3 示例（example 维护的 `config.json`）

```json
{
  "configVersion": 1,
  "provider": {
    "type": "openai-compatible",
    "baseUrl": "https://api.deepseek.com",
    "model": "deepseek-flash",
    "apiKeyEnv": "DEEPSEEK_API_KEY",
    "requestTimeoutMs": 0,
    "connectTimeoutMs": 10000,
    "streamIdleTimeoutMs": 120000,
    "cancelFallbackMs": 30000,
    "maxRetries": 0,
    "extraHeaders": {},
    "extraBody": { "thinking": { "type": "disabled" } }
  },
  "context": { "compressThresholdTokens": 24576, "keepRecentMessages": 8,
               "compressStrategy": "drop-oldest" },
  "tools": {
    "workspaceRoot": "D:/work/axon-demo",
    "maxParallelCalls": 1,
    "disabled": [],
    "osInfo":   { "enabled": true,  "includeHostName": false },
    "fileRead": { "enabled": true,  "maxBytes": 262144 },
    "fileWrite":{ "enabled": false, "maxBytes": 1048576,
                  "allowOverwrite": false, "createParentDirs": false },
    "shell":    { "enabled": false, "timeoutMs": 30000, "maxOutputBytes": 65536,
                  "inheritEnv": false,
                  "envPassthrough": ["PATH", "SystemRoot", "COMSPEC", "PATHEXT",
                                     "TEMP", "TMP", "HOME", "USERPROFILE", "LANG", "LC_ALL", "SHELL"],
                  "allowCwdOverride": false }
  },
  "policy": { "dangerousCommandPolicy": "deny", "requireConfirmationForWrite": false,
              "requireConfirmationForShell": false, "confirmationTimeoutMs": 30000,
              "maxToolRounds": 5, "allowedTools": [] },
  "logging": { "level": "info", "logToolArguments": false, "logAbsolutePaths": false }
}
```

> 密钥**永不写进** JSON：`config.json` 只写 `apiKeyEnv`，example 读环境变量后调用 `config.provider.setApiKey(...)`。

### 6.4 注入流程（example 侧）

```cpp
// 1. 读文件（example 的事；失败用 deepSeekDefaults() 并提示）
// 2. 解析 JSON
axon::Config config;
axon::Error error;
QStringList warnings;
if (false == axon::Config::fromJson(root, &config, &error, &warnings)) {
    // 打印 error.code/fieldPath/message，启动失败；不静默用默认值
}
// 3. 密钥：example 读环境变量，库不读
config.provider.setApiKey(qEnvironmentVariable("DEEPSEEK_API_KEY"));
// 4. 创建客户端（装配 provider/transport/线程池）
axon::Client *client = axon::Client::create(config, this, &error);
// 5.（可选）首次运行无密钥、用户填写后继续：client->setApiKey(key)
```

校验规则：字段缺失用默认值；类型错/越界/枚举非法 → 失败并给出 `fieldPath`；未知字段忽略 + warning（向前兼容）；`workspaceRoot` 非法 → `ConfigInvalidWorkspaceRoot`；`configVersion` 高于库 → `ConfigUnsupportedVersion`。

---

## 7. 异步流式与事件模型

### 7.1 信号清单（04 权威）

| 信号 | 触发 | 次数 |
| --- | --- | --- |
| `started()` | 请求已登记、provider 已受理 | 1 |
| `delta(const QString &)` | 合并后的正文增量（顺序保证、不丢字） | 0..N；非流式不发 |
| `toolCallStarted(callId, toolName)` | 通过校验与策略、即将执行 | 每个 callId 一次 |
| `toolCallFinished(callId, result, error)` | 工具结束（成功/失败/取消），`NoError` 表示成功 | 与 Started 一一对应 |
| `toolApprovalRequested(info)` | 策略要求宿主确认（只做展示） | 0..N |
| `finished(Response)` | 回合正常结束 | 终态，至多 1 次 |
| `failed(Error)` | 网络/协议/超时/内部错误 | 终态，至多 1 次 |
| `cancelled()` | 使用方取消且回合终止 | 终态，至多 1 次 |
| `Client::errorOccurred(Error)` | 全局级错误 | 0..N |

补充约定（R-5/R-6/R-11）：`toolApprovalRequested` **挂 `Request`**（不是 Client），只用于展示，应答走 `ToolApprovalHandler`；`started` 经事件队列投递，`send()` 返回后立即 `connect` 不会丢；`failed(Error)` **不携带正文**，部分结果由已发射的 `delta` 累加；`toolCallFinished` 的 `error.code` 为 `NoError` 表示成功。

### 7.2 终态唯一

```mermaid
stateDiagram-v2
    state "已创建 Created" as Created
    state "运行中 Running" as Running
    state "已完成 Finished" as Finished
    state "已失败 Failed" as Failed
    state "已取消 Cancelled" as Cancelled

    [*] --> Created
    Created --> Running: 发送请求，发 started
    Running --> Running: 收到增量，发 delta
    Running --> Finished: 正常结束，发 finished
    Running --> Failed: 出错，发 failed
    Running --> Cancelled: 取消，发 cancelled
    Finished --> [*]
    Failed --> [*]
    Cancelled --> [*]
```

- 单一收口函数 + 状态机；终态后所有迟到事件丢弃；终态后自动 `deleteLater()`。
- 内部有 `Cancelling` 过渡态（04 §2.4），但对外 `State` 只有 5 个值。
- 取消兜底：`cancel()` 后若 provider 在 `provider.cancelFallbackMs`（默认 30000 ms，R-12）内未给出终态，核心域强制进 `cancelled()` 并记 critical 日志；不复用空闲/总时长超时字段。

### 7.3 流式合并与顺序

- 核心域合并 16 ms 或满 8 KiB 立即冲刷；finished/failed 前强制冲刷；cancelled 丢弃待发增量。
- 空串不发；终态/取消后的迟到增量丢弃。
- 不在持锁状态下回调使用方；槽内 `cancel()`/`deleteLater()` 安全（取消动作发生在干净的事件循环轮次）。
- 非流式同源：同一套解析与终态逻辑，只是不发 `delta`。

### 7.4 取消与超时

| 机制 | 语义 |
| --- | --- |
| 取消 | `Request::cancel()` 同步置位、异步 abort；终态 `cancelled()`；不携带 `Error` |
| 连接超时 | 请求发出 → 响应头，默认 10 s（适配器） |
| 空闲超时 | 上一次收到任意字节 → 下一个字节，默认 120 s（适配器；注释/空行也算活跃） |
| 总时长 | 请求发出 → 终态，默认 0（关闭）；核心域实现，覆盖含工具循环的整轮（`Timeout` + `detail=total`） |

---

## 8. 线程与生命周期

### 8.1 线程总览（04 权威）

```mermaid
flowchart TB
    subgraph T1["Client 所属线程（宿主线，必须有事件循环）"]
        C["Client / Session / Request<br/>公开信号在此发射"]
        P["内置 LlmProvider + QNAM<br/>（私有 .cpp）"]
        TM["超时 / 合并节流 QTimer"]
        E["工具执行器：校验、策略、确认、调度"]
    end
    subgraph T2["工具线程池（每 Client 一个 QThreadPool）"]
        W1["Tool::execute（允许阻塞）"]
    end
    subgraph T3["Qt 内部线程（不受库控制）"]
        DNS["DNS / 网络后端"]
    end
    UI["宿主 UI / 业务槽"]
    P --> DNS
    E -->|"QRunnable：参数副本 + 取消标志"| W1
    W1 -.->|"invokeMethod 回投"| E
    C -.->|"信号（同线程直连）"| UI
```

### 8.2 线程规则

| 规则 | 内容 |
| --- | --- |
| 网络 | **不设网络线程**：provider 与 QNAM 都在 Client 线程，惰性创建（创建前要求 `QCoreApplication` 存在，否则 `ConfigInvalid`），每 provider 一个 QNAM |
| 工具 | 每 Client 一个 `QThreadPool`，`maxThreadCount = qMax(2, tools.maxParallelCalls)`；惰性创建；工具线程无事件循环，`QProcess` 用轮询等待；线程名 `axon-tool` |
| 析构 | `~Client`：取消所有在途请求 → `pool->clear()` → `waitForDone(2000)`（唯一受控阻塞，超时记 critical）→ 销毁 provider/QNAM；必须在 `QCoreApplication` 销毁前完成 |
| 跨线程投递 | 一律 `QMetaObject::invokeMethod(context, lambda, Qt::QueuedConnection)`，**即使同线程也排队**（避免在 `readyRead` 栈帧里重入业务代码）；禁止 `BlockingQueuedConnection`（测试除外） |
| 亲和校验 | `Client` 记录创建线程，公开方法入口校验；跨线程调用记日志并返回 `ConfigInvalid` |
| 禁止 | 跨线程 emit 公开信号；在工具线程碰 QObject/UI；在事件处理中途析构 `Client`（Example 演示在退出流程析构） |

### 8.3 Qt 5.12 / C++11 陷阱（摘要）

| 陷阱 | 对策 |
| --- | --- |
| `QNetworkReply::error` 在 5.15 弃用 | 版本宏封装 / `QOverload` |
| `QProcess::finished` 重载 | `QOverload<int, QProcess::ExitStatus>::of(...)` |
| `QNetworkRequest::setTransferTimeout` 是 5.15+ | 5.12 用适配器 `QTimer` |
| `invokeMethod` functor 重载需 5.10+ | 5.12 可用，必须传 context object |
| `QJsonObject` 元类型注册因版本而异 | 不把 `QJsonObject` 直接放信号（放 `ToolResult` 值类型里） |
| `QStringLiteral` 被风格规范禁止 | 统一 `QString("...")`；热路径 `static const QString` |
| 源码编码 | UTF-8 无 BOM；MSVC `/utf-8` |

---

## 9. 集成方式

### 9.1 四条路径

| 路径 | 适用 | 侵入度 | 状态 |
| --- | --- | --- | --- |
| `add_subdirectory` | 源码同仓/子模块 | 最低 | **主推** |
| `FetchContent`（`SOURCE_SUBDIR lib`，CMake 3.18+） | 一条命令拉源码 | 低 | **主推** |
| `find_package(Axon CONFIG)` + 安装导出 | 预编译交付、多工程复用 | 中 | 提供 |
| qmake | 纯 qmake 工程 | 低 | 不承诺（可自行加 `.pri`） |

```cmake
# 使用方（add_subdirectory）
set(AXON_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(AXON_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/Axon/lib Axon)
target_link_libraries(my_app PRIVATE Axon::Axon)
```

### 9.2 CMake 目标

```cmake
cmake_minimum_required(VERSION 3.16)           # 最低 3.16；顶层判断用 CMAKE_SOURCE_DIR 比较（R-13）
# 作为子目录时默认不构建 Tests/Example：
# if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR) ... endif()
add_library(Axon ${AXON_SOURCES})
add_library(Axon::Axon ALIAS Axon)
target_compile_features(Axon PUBLIC cxx_std_11)
set_target_properties(Axon PROPERTIES AUTOMOC ON AUTOUIC OFF)
target_link_libraries(Axon PUBLIC Qt5::Core PRIVATE Qt5::Network)
target_compile_definitions(Axon PRIVATE AXON_BUILDING_LIBRARY)
# 静态库需把 PRIVATE 依赖传播给使用方：
# target_link_libraries(Axon INTERFACE $<LINK_ONLY:Qt5::Network>)
```

- 默认 `STATIC`，`-DAXON_SHARED=ON` 或 `BUILD_SHARED_LIBS=ON` 切动态库；`AXON_EXPORT` 封装 `__declspec(dllexport/import)` 或 visibility 属性。
- 安装导出：`install(TARGETS Axon EXPORT AxonTargets ...)` + `AxonConfig.cmake`（含 `find_dependency(Qt5 5.12 COMPONENTS Core Network)`——**Network 必须一起 `find_dependency`**，否则静态库 INTERFACE 的 `$<LINK_ONLY:Qt5::Network>` 会让消费者在生成阶段报"target Qt5::Network not found"）+ `AxonConfigVersion.cmake`（`write_basic_package_version_file`，同主版本兼容，`find_package(Axon 0.1)` 可解析）；`src/` 不安装。

### 9.3 最小接入 6 步

1. 引入并链接 `Axon::Axon`（确认已 `find_package(Qt5 COMPONENTS Core)`；动态库还需 `Network`）。
2. example 侧读 `config.json` + 环境变量 → `Config::fromJson` → `validate`。
3. `Client::create(config, parent, &error)`；失败展示 `error.message` 并中止。
4. （可选）启用工具：`setToolEnabled`；挂 `ToolApprovalHandler`。
5. `session->send(...)`，连 `delta`/`finished`/`failed`/`cancelled`；`Request` 终态自动释放。
6. 退出时随 `parent` 析构，或 `delete client`（会取消全部在途请求）。

### 9.4 集成失败模式

| 现象 | 原因 | 处置 |
| --- | --- | --- |
| 链接报 `QNetworkAccessManager` 未定义 | 静态库 PRIVATE 依赖未传播 | 库侧 `$<LINK_ONLY:Qt5::Network>`；使用方兜底 `COMPONENTS Network` |
| 头文件找不到 QtCore | 未链接 `Qt5::Core` | 库以 `PUBLIC` 表达 |
| 动态库大量未导出符号 | 缺 `AXON_EXPORT` | 统一导出宏，不用 `WINDOWS_EXPORT_ALL_SYMBOLS` |
| `connect` 运行时报无此信号 | 前置声明/版本不匹配 | 公开头完整声明 `Q_OBJECT` 类；版本宏校验 |
| 信号在错误线程触发崩溃 | 跨线程直接调 API | Debug 断言 + 文档；`invokeMethod` 回投 |
| 首次请求卡到超时 | 代理/TLS 后端缺失 | `NetworkError`/`Timeout` 区分；Example 提供连通性自检 |

---

## 10. 测试策略

### 10.1 分层

| 层 | 范围 | 依赖 | 判定 |
| --- | --- | --- | --- |
| 单元 | 配置解析/校验、错误映射、SSE 分帧、JSON 编解码、路径围栏、危险命令规则 | 无网络无进程 | 纯函数断言 |
| 契约 | 协议事件序列（`FakeHttpTransport` 可控分片）、工具执行（`FakeTool`/临时目录）、请求状态机（`FakeLlmProvider`） | 仓库内假件 | QtTest + `QSignalSpy` |
| 端到端 | Harness 示例离线跑通"流式 + 工具调用"；真实网络仅手工验证 | FakeBackend | 手工/不进门禁 |

约束：阶段 3 测试**完全不联网**、毫秒级、可重复；禁止 `sleep`（用 `QTRY_*`）；平台专有项 `QSKIP` 必须打印原因。

### 10.2 用例清单（摘要，详见分册）

- 协议（02 §8.3，P-01～P-20）：1 字节切片中文不出现 U+FFFD、注释/空行不产生 delta、`[DONE]` 与 `finish_reason` 两种收尾、无 `[DONE]` 断流、`tool_calls` 交错分片聚合、429 的 `retryAfterMs`、401 错误体脱敏、线程误用、队列投递顺序、sink 析构后不崩。
- 工具（03 §8.3，T-01～T-36）：围栏越界/符号链接逃逸、读写大小上限、原子写、非 UTF-8、危险命令表驱动、确认超时/重复应答、Shell 超时杀进程树、输出截断不死锁、环境变量隔离（`DEEPSEEK_API_KEY` 不泄漏）、事件线程、串行化、注销后销毁、工具循环上限。
- 异步（04 §8.3，A-01～A-17）：终态唯一、`delta` 早于终态、取消唯一、总超时、`deleteLater`、槽内取消/`deleteLater`、跨线程连接、工具事件线程、串行、无事件循环创建失败、头文件卫生。

阶段 3 覆盖明细以各 `tst_*.cpp` 文件头「覆盖/延后」表为准（含 P/T/A 编号），主文档不再双写。

### 10.3 守卫（阶段 2 落地）

守卫脚本：`lib/Axon/cmake/CheckPublicHeaders.cmake`（`AxonGuards` 目标；同时注册为 CTest 用例 `axon_public_headers`）；
公开头自包含由 CMake 的 `AxonHeaderHygiene` 目标逐头单独编译。任一守卫失败即阻断（阶段 2 起生效）。

| 守卫 | 做法 |
| --- | --- |
| 公开头仅 QtCore | 扫描 `include/Axon/*.h` 的 `#include <Qt*`，只允许 `QtCore` |
| 头数量与名字 | 必须正好 **13 个**且名字与 §3.1 一致；新增/删除头须同步文档与本脚本的期望清单 |
| 禁词 | 公开头（**去掉注释后**）不得出现 `QNetworkAccessManager`、`QProcess`、`QThread`、`QThreadPool`、`QTimer`、`QEventLoop`、`QFile`、`QLoggingCategory`、`QStringLiteral`、`std::`（注释里提到不算违规） |
| 自包含 | 每个公开头单独作为一个 TU 编译（`AxonHeaderHygiene` 只给 `Qt5::Core` 头路径） |
| 分层 | `src/core/**` 禁 `QtNetwork`/`QProcess`/`QFile`/`QDir`/`QSettings`/`QStandardPaths` 的 include；`src/adapter/protocol/**` 不得 include `adapter/net/` 私有头 |

---

## 11. 阶段 2 文件清单与验收

### 11.1 目录与文件（②骨架 ③Tests ④实现 ⑤Example）

```txt
lib/
├─ CMakeLists.txt                        ②  入口：选项、子目录、安装导出
├─ Axon/
│  ├─ CMakeLists.txt                     ②  目标 Axon + 别名 + 守卫挂载
│  ├─ cmake/CheckPublicHeaders.cmake     ②  公开头/分层守卫脚本（AxonGuards 目标与 CTest 用例共用）
│  ├─ include/Axon/                      ②  13 个公开头（仅 QtCore）
│  │  ├─ Export.h Version.h Types.h Error.h
│  │  ├─ ProviderConfig.h Config.h ToolPolicy.h Tool.h
│  │  ├─ LlmProvider.h Client.h Session.h Request.h Axon.h
│  └─ src/
│     ├─ core/                                   ②  阶段 2 只有桩：构造/析构/空实现，无业务逻辑
│     │  ├─ Client.cpp  Session.cpp  Request.cpp  ToolContext.cpp       ②
│     │  ├─ private/Client_p.h  Session_p.h  Request_p.h  ToolContext_p.h  ②
│     │  └─ （阶段 4 新增）Conversation/ToolLoop/ContextCompactor/Config/Error、LlmProvider/ProviderConfig.cpp、ToolExecutor.cpp/.h、private/ToolRegistry.h  ④
│     ├─ composition/DefaultComposition.cpp/.h    ④  唯一 new 适配器的 TU
│     ├─ adapter/protocol/                       ④  OpenAiCompatibleProvider、SseParser、JsonCodec、ErrorMapper
│     ├─ adapter/net/                            ④  IHttpTransport.h、QtNetworkTransport
│     ├─ adapter/tools/                          ④  OsInfoTool、FileReadTool、FileWriteTool、ShellExecTool、PathGuard
│     │                                              （ToolPolicyImpl/ShellCommandGuard 为纯 QtCore 领域策略，实现在 src/internal；adapter/tools/ToolPolicyImpl.h 仅为测试契约保留的转发头，R4）
│     └─ internal/                               ④  AxonLog、ThreadCheck、Version、ShellCommandGuard、ToolPolicyImpl（纯 QtCore 领域策略、无 I/O，core 直用；R4）；元类型注册已并入 src/core/Client.cpp 的 registerAxonMetaTypes（无独立 MetaTypes 文件）
├─ Tests/
│  ├─ CMakeLists.txt                             ③  每个 tst_*.cpp 一个目标 + add_test
│  ├─ tst_config / tst_error / tst_sse / tst_request_state
│  ├─ tst_tools_file / tst_tools_shell / tst_tool_policy / tst_async / tst_approval
│  ├─ fake/FakeLlmProvider、FakeHttpTransport、FakeTool、FakeApprovalHandler
│  └─ consumers/addsub、findpkg                  ③  A9 消费者样例（独立工程，不参与主构建）
└─ Example/
   ├─ common/ExampleConfig.cpp/.h                ⑤  读 config.json + env → Config
   ├─ Chat/ Tool/ ToSoftware/ Harness/           ⑤  四场景示例（Harness 可离线）
   └─ config.example.json                        ⑤  示例配置（密钥留空）
```

> 阶段 2 实际落地与上表的对应：13 个公开头齐全；`src/core` 只有 4 个桩 `.cpp` 与 4 个 `_p.h`（其余标 ④ 的留给阶段 4）；公开头/分层守卫脚本在 `lib/Axon/cmake/CheckPublicHeaders.cmake`（②，**不在** `lib/Tests/`；Tests 阶段只加调用它的 CTest 用例）；`AxonConfig.cmake`/`AxonConfigVersion.cmake` 由 CMake 生成到构建目录，随安装一同导出。

> 阶段 4 的工具执行器类名登记（N-07）：`ToolExecutor`（`src/core/ToolExecutor.cpp/.h`）。`Axon/Tool.h` 已声明 `friend class ToolExecutor;`，执行器用它填充 `ToolContext` 的 `workspaceRoot`/`callId`/`requestId`（03 §3.1.3）；**类名改动必须同步 `Tool.h` 与本表**，否则 `ToolContext` 的私有数据无人可写。

### 11.2 验收标准（阶段 2）

| 编号 | 验收项 | 判定 |
| --- | --- | --- |
| A1 | 公开头仅 QtCore | 守卫脚本通过 |
| A2 | 公开头自包含 | 每个头单独编译通过 |
| A3 | 13 个头与第 3 章签名一致、Doxygen 注释齐全 | 逐项核对 |
| A4 | 公共 API 无 `throw`、边界 `catch(...)` 桩就位 | 检查 |
| A5 | `ErrorCode` 覆盖 02 §7.1 / 03 §3.3 全部码 | 对照表 |
| A6 | `Config::fromJson/validate/deepSeekDefaults` 签名与默认值 | 核对 |
| A7 | 终态唯一状态机与信号声明齐全 | 检查 |
| A8 | 构建（有环境时） | 通过；**无环境则记"未编译验证"，不得记为通过** |
| A9 | 消费者样例（`add_subdirectory` 与 `find_package`）可配置 | 配置阶段通过 |
| A10 | 静态库依赖传播 | 消费者不手动加 `Qt5::Network` 也能链接 |
| A11 | 文档同步（本文/AGENTS.md/分册） | 评审 |
| A12 | 示例骨架目录就位（可离线占位） | 检查 |

**阶段 2 只做骨架**：头文件 + pimpl 桩 + CMake + 守卫；功能实现留阶段 4，测试留阶段 3，示例见阶段 5。

**A4 / A9 的阶段 2 状态（显式记录，不静默跳过）**：

- **A4（公共 API 无 `throw`、边界 `catch(...)` 桩）**：阶段 2 的 `.cpp` 只有构造/析构/空实现，没有"公共入口函数体"可收口，因此**本阶段不落 catch 桩**。延后到**阶段 4**：实现协议、工具与核心域时，每个公共入口统一 `try { ... } catch (...) { → InternalError }`（01 分册 E2），并在阶段 3 增加"公共 API 不抛异常"的用例锁死。阶段 2 只验"没有 `throw`"（静态扫描）。
- **A9（消费者样例：`add_subdirectory` 与 `find_package` 各一份）**：**阶段 3 已落盘**——`lib/Tests/consumers/addsub`（子目录集成）与 `lib/Tests/consumers/findpkg`（`find_package(Axon 0.1)` 安装导出），均为独立最小工程、不参与主构建（见 `lib/Tests/README.md` §4）。判据仍是"**配置阶段**通过"；依赖本阶段已就位的导出骨架（`AxonConfig.cmake` 含 `Core+Network` 的 `find_dependency`、`AxonConfigVersion.cmake`、`AxonTargets.cmake`）与**可构建环境**——当前仓库无编译器与 Qt 套件，故"未配置、未编译验证"，不标"已通过"。
- A8（构建）维持原判：**无环境记"未编译验证"，不得记为通过**。

---

## 12. 风险与待定项

### 12.1 风险

| 编号 | 风险 | 影响 | 缓解 |
| --- | --- | --- | --- |
| RK-1 | 无编译环境，骨架"看起来能编" | 高 | 阶段 2 先补环境；否则显式记"未编译验证" |
| RK-2 | SSE 粘包/半包、UTF-8 截断 | 中 | 字节缓冲 + 行级解码；1 字节切片测试 |
| RK-3 | 静态库依赖传播漏配 | 中 | `$<LINK_ONLY>` + 消费者样例验收 |
| RK-4 | 线程亲和误用 | 中 | 入口校验 + Debug 断言 + 文档 |
| RK-5 | 值类型布局变化破坏 ABI | 低 | 不承诺值类型跨版本 ABI；主推源码集成 |
| RK-6 | 高 token 速率信号风暴 | 中 | 16 ms / 8 KiB 合并；实测再调 |
| RK-7 | 工具越权（Shell 注入/路径穿越） | 高 | 默认全关 + 围栏 + 策略 + 确认 + 白名单环境 |
| RK-8 | 厂商字段漂移 | 中 | 未知字段忽略；默认值集中在 `deepSeekDefaults()` |
| RK-9 | 模型幻觉工具名/参数 | 中 | 二次校验 + 回填错误消息，不崩溃 |
| RK-10 | 密钥泄漏（日志/异常/配置） | 高 | `setApiKey` 唯一入口 + 脱敏 + 配置禁写密钥 |

### 12.2 待定项

| 编号 | 待定 | 何时定 |
| --- | --- | --- |
| Q-1 | 流式合并参数是否开放为配置（当前硬编码 16 ms/8 KiB） | 阶段 4 实测后 |
| Q-2 | 上下文压缩的具体裁剪算法（当前只定阈值与保留条数） | 阶段 4 |
| Q-3 | 是否提供同步封装（`Axon/Sync.h`） | 有 CLI/脚本使用方时 |
| Q-4 | 动态库 ABI 承诺是否收紧（值类型 pimpl 化） | 若动态库成为主交付方式 |
| Q-5 | 重试封装是否内置（当前只给 `retryable`/`retryAfterMs`） | 实测限流频繁时 |
| Q-6 | 阶段 2 复评残留 N-01～N-09（导出判据表、include 预算、ToolExecutor 登记、取消后 delta 语义等，均非阻塞） | 已关闭（N-01～N-09 于阶段 3 关闭；N-01 见 Export.h 判据表、N-07 见测试 include 路径） |

### 12.3 分册冲突裁决记录

| 编号 | 冲突 | 裁决 | 理由 |
| --- | --- | --- | --- |
| C-1 | 默认模型：01/03 写 `deepseek-chat`，02 写 `deepseek-flash` | **`deepseek-flash`**；`deepseek-chat` 作历史别名保留兼容；模型名可由配置覆盖 | 02 负责协议与官方默认值，以官方当前模型名为准；模型名是数据不是常量 |
| C-2 | 超时字段名与默认值：01/04 曾用 `idleTimeoutMs`/`totalTimeoutMs`；03 用 `connectTimeoutMs`/`streamIdleTimeoutMs`/`requestTimeoutMs` | 采用 **03 命名**：连接 10 s、空闲 120 s、总时长 0（关闭） | 字段定义只应有一处；空闲 120 s 覆盖思考模式首 token 长等待，第三方网关多不发 keep-alive |
| C-3 | 总超时错误码：04 §6.3 写 `TimeoutTotal`，01 只有 `Timeout` | 统一为 **`Timeout`**，用 `detail` 标注 connect/idle/total | 避免枚举膨胀；三档差异只影响提示文案，`retryable` 相同 |
| C-4 | 工具信号：01 曾定 `toolCallStarted(ToolCall)` + `toolCallFinished(ToolCall,Result)` + `toolCallFailed`；04 定 `callId/toolName` + 单一 `toolCallFinished(callId,result,error)` | 采用 **04 签名**（单一终态信号，`NoError` 表示成功） | 04 是异步模型权威；信号数更少、终态唯一更易验证 |
| C-5 | 工具确认回调：03 用 `std::function<void(bool)>`，01/04 禁止 STL 出现在公开头 | 改为纯虚接口 **`ToolApprovalReply::complete(bool)`** | ABI 安全、Qt5 风格一致、符合公开头约束 |
| C-6 | 运行期配置：03 §6.3 示例用 `client.configure(config)` + `setApiKey()`；01 用 `Client::create(config)` | 创建时注入 `Config`；**保留 `Client::setApiKey()`**（首启无密钥场景）；**不提供 `configure()`**，整体重配置 = 重建 Client | 避免"半重配置"语义与在途请求冲突；密钥单独入口有真实场景 |
| C-7 | 头文件分组：04 引用 `Message.h`/`Response.h`/`ToolContext.h`；02/03 用 `Types.h`/`Tool.h` | 按第 3.1 节 **13 头清单**：`ChatMessage`/`Response` 归 `Types.h`，`ToolContext` 归 `Tool.h` | 值类型集中、头数量可控；04 的示例文件名视为示意 |
| C-8 | 公开头数量：04 §10 写 12 个，01 现为 13 个 | **13 个**（多出的 `ToolPolicy.h`） | 策略是独立值对象，被 `Config` 与工具文档共同引用 |
| C-9 | `QStringLiteral` 在早期示例中出现 | 统一 `QString`（禁止 `QStringLiteral`） | cpp-qt-style 硬规则 |
| C-10 | 线程模型：01 早期写"库内网络 worker 线程" | **不设网络线程**；QNAM 在 Client 线程事件驱动，唯一自管线程是工具线程池 | 02 §2.3 与 04 §3.3 一致结论；少一个线程少一类亲和 bug |

> 说明：C-1～C-10 是首次汇总时的裁决；t6 评审（needs_revision，13 Major + 13 Minor）后，以下 R-1～R-14 给出**唯一口径**并覆盖此前不完整处。分册作者按 R 表回写；本文与 R 表冲突时以 R 表为准。

### 12.4 阶段 1 评审回写裁决（R-1～R-14）

唯一口径速查：

| 编号 | 结论（唯一口径） | 受影响文件 |
| --- | --- | --- |
| R-1 | `ToolSpec` 唯一定义在 `Axon/Types.h`；`parameters` 类型为 `QJsonObject`（JSON Schema 对象）；`Tool::parametersSchema()` 是端口方法名，**保留**（旧名仅指字段，已移除） | 01 §3.1/§6/§B.1、03 §3.4、主文档 §3.1/§3.2 |
| R-2 | `ChatRequest` 增加 `bool stream = true;`；适配器按其决定 SSE 或一次性 JSON；非流式时适配器发一次 `onContentDelta(全文)`，核心域只累加、**不 emit 公开 `delta`** | 02 §2.1/§3.2/§4.1/§5.3、主文档 §3.2/§4.1/§7.1、01 §3.1 |
| R-3 | 密钥唯一载体是 `ProviderConfig`（`setApiKey()/apiKey()`，`toJson()` 打码）；`Client::setApiKey()` 仅作运行期覆盖；JSON 配置只写 `apiKeyEnv`；空密钥在**首次请求前**本地失败 `ConfigMissingApiKey`（不发请求） | 02 §4.3/§7.1、03 §6.5、01 §3.4、主文档 §4.5/§6 |
| R-4 | SSE 单层上限：未分帧缓冲与单个事件均 **≤ 1 MiB**，超限 `ParseError` + abort；撤回 02 的 8 MB | 02 §5.2、04 §4.2、AGENTS §4、主文档 §4.3、测试 P-04/P-06 |
| R-5 | `failed(Error)` **不携带正文**；部分结果由已发射的 `delta` 累加；`StreamInterrupted` 的 message 提示"以 delta 为准" | 02 §5.4、04 §2.2、主文档 §7.1 |
| R-6 | `started()` **必须经事件队列投递**（`invokeMethod`/`singleShot(0)`），不得在 `send()` 栈内同步发射；示例保持 `send()` 后立即 `connect`（队列投递保证不丢） | 04 §2.2/§4.1、01 §3.2/§3.6、主文档 §2.5/§3.8/§7.3 |
| R-7 | 工具开关等公开方法**仅 Client 线程**；跨线程 = 误用，Debug 断言、Release 返回 false + warning；线程误用统一错误码 **`ConfigInvalid`** | 03 §4.2、01 §3.2、04 §3.8、02 §2.3 |
| R-8 | Shell 只接受**单一 `command` 字符串**，经系统 shell 执行（Windows `cmd.exe /c`、Unix `/bin/sh -c`）；不提供 program+args | 主文档 §5.3、03 §5.4.1 |
| R-9 | 配置补 `provider.extraBody`（默认 `{"thinking":{"type":"disabled"}}`）与 `provider.cancelFallbackMs`；删除 `provider.preset`（统一 `type="openai-compatible"`）；`baseUrl` 类型 **QString** | 03 §6.2/§6.3、02 §4.4、04 §1.2、主文档 §6.2/§6.3/附录 C、01 §3.1 |
| R-10 | `ToolApprovalReply` 由**库创建并持有**；handler 不得 delete；`complete(bool)` 只接受一次、可从任意线程调用（内部回投）；完成/超时/请求取消后库 `deleteLater()` | 01 §3.4、03 §5.5.2、04 §5.5、主文档 §3.4、测试 T-18/T-20 |
| R-11 | `Request` 共 **8 个信号**，含 `toolApprovalRequested(const axon::ToolCallInfo &)`（挂 Request）；`toolCallStarted(callId,toolName)`、`toolCallFinished(callId,result,error)` 以 04 §2.2 为准 | 04 §2.2、01 §7.3、主文档 §7.1 |
| R-12 | 取消兜底由核心域实现，时基为新增字段 `provider.cancelFallbackMs`（默认 30000）；不复用 `streamIdleTimeoutMs`（适配器层 120 s）与 `requestTimeoutMs`（默认 0） | 01 §3.5、03 §6.2、04 §2.4/§6.3/A-04、主文档 §7.2 |
| R-13 | 私有文件命名按主文档 §11.1（`*_p.h`、`AxonLog.h`、`OsInfoTool.*`、`ShellExecTool.*`、`FakeLlmProvider.*` 等）；CMake 最低 **3.16**，顶层判断用 `CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR`；端口基类允许内联虚析构，pimpl 类析构必须在 `.cpp` | 01 §4.2/§5.4/§6、02 §十、04 §1.1/§10、AGENTS §3/§4 |
| R-14 | 其余 Minor 合并处置（见下表） | 各分册 |

逐条要点：

**R-1 工具定义类型归属。** `ToolSpec` 是协议与工具共同使用的值类型，放 `Types.h` 可让 `ChatRequest` 自包含、避免 `Types.h → Tool.h` 依赖；`Tool.h` 只保留端口与执行相关类型（`Tool`/`ToolContext`/`ToolResult`/`ToolCallInfo`/`ToolApprovalHandler`/`ToolApprovalReply`）。字段改名只发生在值类型上：`ToolDefinition` → `ToolSpec`、`ToolDefinition::parametersSchema` → `ToolSpec::parameters`；**端口方法 `Tool::parametersSchema()` 不变**（03 §3.1 与主文档 §3.4 一致）。01 附录 B.1 中"`parametersSchema` 旧名不再使用"的表述改为"字段名改为 `parameters`；`Tool::parametersSchema()` 保留"。

**R-2 流式标志。** 端口不表达流式就无法实现"非流式请求"（02 §4.1 的"由调用 API 决定"缺载体）。在 `ChatRequest` 增加 `bool stream = true;`，由 `RequestOptions.stream` 赋值；适配器在 `stream=true` 时发 SSE 并附 `stream_options.include_usage`，`false` 时发普通 JSON 并只解析一次。非流式在**适配器内部**同样合成一次 `onContentDelta(全文)`（保证解析路径同源），但核心域在 `RequestOptions.stream=false` 时只累加到 `Response`、不发射公开 `delta`（与 04 §4.6、主文档 §7.1 一致）。

**R-3 密钥入口。** 采用 `ProviderConfig` 值对象承载（`setApiKey()`/`apiKey()`，`toJson()` 打码、日志脱敏），example 读环境变量后写入值对象再 `Client::create`；`Client::setApiKey()` 只用于运行期覆盖（首启无密钥、密钥轮换）。JSON 配置仍**禁止**写密钥（只写 `apiKeyEnv`），因此 03"配置文件不写密钥"的安全结论不变；03 §6.5"不进 Config 值对象"改为"不进 JSON；值对象内私有持有、`toJson` 打码"。空密钥检查放在**首次请求前**（`Config::validate()` 不强制，兼容本地网关），返回 `ConfigMissingApiKey`，消息带 `apiKeyEnv` 变量名。

**R-4 SSE 上限。** 定**单层 1 MiB**：解帧前的累积缓冲与单个事件都不得超过 1 MiB。理由：单事件 >1 MiB 的模型输出没有真实场景（工具参数与正文都有更小的业务上限），两层上限只会让测试断言含糊。02 §5.2 的"单帧 8 MB"删除；04 §4.2 与 AGENTS §4 保持 1 MiB；测试 P-04（分片）与 P-06（收尾）统一按 1 MiB 断言。

**R-5 部分结果。** `failed(const Error &)` 不带正文——`Error` 是错误描述值对象，塞正文会让错误统计、日志与重试判断都被污染。部分结果 = 使用方自己拼接已收到的 `delta`；`StreamInterrupted` 的 `message` 明确写"已收到部分内容，请以 delta 为准"。02 §5.4 的"failed 携带部分结果"删除。

**R-6 `started` 时序。** `send()` 内**不发射任何公开信号**：请求对象构造完即返回，`started` 经事件队列投递（`QMetaObject::invokeMethod(..., Qt::QueuedConnection)` 或 `QTimer::singleShot(0, ...)`）。这样"先 send 后 connect"与"先 connect 后 send"都能收到 `started`，A-01（`QSignalSpy`）可稳定断言"`started` 恰 1 次且早于 `delta`/终态"。示例保持 `send()` 后立即 `connect`（队列投递保证不丢），不再要求调用方必须先连接。

**R-7 线程亲和。** `registerTool`/`unregisterTool`/`setToolEnabled`/`availableTools`/`isToolBusy`/`setApiKey`/`setToolApprovalHandler` 与 `Session`/`Request` 方法一样**只能在 Client 线程调用**（01 L2、04 §3.8）。跨线程属于使用方错误：Debug 断言；Release 下返回 `false`（查询类返回空）并记中文 warning，不静默排队。错误码统一 **`ConfigInvalid`**（含义：配置/用法非法），`InvalidArgument` 只用于参数内容非法（如工具名格式）。

**R-8 Shell 模型。** 以 03 为准：唯一形态是 `command` 字符串经系统 shell 执行（`cmd.exe /c`、`/bin/sh -c`），不提供 `program + args`。理由：模型更擅长写整条命令；多一种形态就多一套参数校验与注入面。代价是**命令注入是固有风险**：危险命令规则按 shell 语法匹配（`rm -rf`、`curl|sh` 等），变形/别名/脚本文件可绕过——因此安全依赖"默认关闭 + 围栏 + 宿主确认"，文档显著声明，不承诺"安全"。

**R-9 配置字段。** 03 §6.2 补三处：`provider.extraBody`（`QJsonObject`，默认 `{"thinking":{"type":"disabled"}}`，合并规则为"预设打底、用户键覆盖"，见 02 §3.2）；`provider.cancelFallbackMs`（默认 30000，见 R-12）；删除 `provider.preset`（改为 `type="openai-compatible"`，预设由 `Config::deepSeekDefaults()` 物化）。`baseUrl` 统一 **QString**（JSON 原值；规范化与校验在 02 §3.4），04 §1.2 的 `QUrl` 行改为"不用于 baseUrl"或删除。

**R-10 确认应答所有权。** 每次需确认的调用由**库**创建一个 `ToolApprovalReply` 并持有，`requestApproval(const ToolCallInfo &, ToolApprovalReply *reply)` 只把裸指针借给 handler；**handler 不得 delete、不得保存裸指针跨请求**。`complete(bool)` 只接受一次（原子置位，重复调用忽略并记 warning），可从任意线程调用（实现内部 `invokeMethod` 回投 Client 线程）。以下三种情况由库 `deleteLater()` 释放 reply：`complete` 被调用、`confirmationTimeoutMs` 超时、请求被取消；超时后迟到的 `complete` 丢弃。Doxygen 必须写明"不拥有、不得删除、只调一次"。

**R-11 信号集合。** `Request` 8 个信号：`started`、`delta`、`toolCallStarted(callId,toolName)`、`toolCallFinished(callId,result,error)`、`toolApprovalRequested(info)`、`finished`、`failed`、`cancelled`；`Client::errorOccurred` 只承载全局错误。`toolApprovalRequested` **挂 `Request`**（一次请求内的调用，挂 Client 会丢上下文），只用于展示；应答走 R-10 的 handler。

**R-12 取消兜底。** 核心域新增 `provider.cancelFallbackMs`（默认 30000，范围 1000～300000）：`cancel()` 后若 provider 在该时长内未给出终态，核心域强制 `cancelled()` 并记 critical 日志。不复用 `streamIdleTimeoutMs`（适配器层、默认 120 s、语义是"无字节"）与 `requestTimeoutMs`（默认 0 = 关闭）。A-04 用短值（如 200 ms）断言"必进 cancelled 且恰 1 次"。

**R-13 命名、CMake 与内联。** 私有文件唯一口径见主文档 §11.1：`src/core/private/<Class>_p.h`；`src/internal/AxonLog.h`、`ThreadCheck.h`、`Version.h`、`ToolPolicyImpl.*`、`ShellCommandGuard.*`（领域策略，core 直用；`adapter/tools/ToolPolicyImpl.h` 为测试契约转发头，R4）；元类型注册在 `src/core/Client.cpp`（`registerAxonMetaTypes`，无独立 `MetaTypes.h/.cpp`）；协议 `OpenAiCompatibleProvider.*`、`SseParser.*`、`JsonCodec.*`、`ErrorMapper.*`；传输 `IHttpTransport.h`、`QtNetworkTransport.*`；工具 `OsInfoTool.*`、`FileReadTool.*`、`FileWriteTool.*`、`ShellExecTool.*`、`PathGuard.*`；测试假件目录 `Tests/fake/`（小写），文件 `FakeLlmProvider.*`、`FakeHttpTransport.*`、`FakeTool.*`。CMake 最低 **3.16**；顶层判断用 `CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR`（不用 3.21 的 `PROJECT_IS_TOP_LEVEL`）；`FetchContent(SOURCE_SUBDIR)` 需 3.18+，3.14～3.17 用 `FetchContent_GetProperties` 回退。内联虚析构：**端口基类豁免**（纯虚接口、无数据成员，`virtual ~LlmProvider() = default;` 可内联，ABI 稳定）；**pimpl 类不允许**（`QScopedPointer<Private>` 需要完整类型，析构必须在 `.cpp` 定义）。

**R-14 其余 Minor 合并处置。**

| 评审项 | 处置 | 回写方 |
| --- | --- | --- |
| MIN-01（02 的 Error 示例缺 fieldPath/默认码错） | 删除示例，改为"错误模型见 01 §3.4" | 02 |
| MIN-02（03 旧名 AuthError/ProtocolError、事件载荷 requestId、cancelRequest） | 改 `AuthFailed`/`ParseError`；事件载荷用 callId；取消用 `Request::cancel()`/`Session::cancelAll()` | 03 |
| MIN-03（02 跨线程误用直接调 sink） | 不回调 sink：记中文日志并返回 0，由核心域报 `ConfigInvalid` | 02 |
| MIN-04（`Client::create` 重载歧义） | 第二个工厂改名 `Client::createWithProvider(config, provider, parent, error)` | 01、主文档 |
| MIN-05（`ToolContext` pimpl 不完整） | 声明 `~ToolContext();` + `Q_DISABLE_COPY(ToolContext)`，析构在 `.cpp` | 01、主文档、03 |
| MIN-06（私有文件命名多口径） | 按 R-13 唯一口径；删除"以对方为准"表述 | 01、02、04、AGENTS |
| MIN-07（03 的 Config 片段缺 `deepSeekDefaults/toJson`） | 注明"仅列本册关注接口，完整见 01 §3.3" | 03 |
| MIN-08（v1 重试含糊） | v1 **不内置**自动重试循环；只给 `retryable`/`retryAfterMs`；`maxRetries` 字段保留但库不实现循环 | 02 |
| MIN-09（非流式 delta 层次） | 并入 R-2：适配器合成一次 `onContentDelta`，核心域不 emit 公开 `delta` | 02、04 |
| MIN-10（CMake 版本口径） | 并入 R-13：最低 3.16，不用 `PROJECT_IS_TOP_LEVEL` | 01 |
| MIN-11（内联虚析构） | 并入 R-13：端口豁免、pimpl 禁止 | 01、04 |
| MIN-12（"多种接口"口径） | G3 补一句："v1 内置仅 OpenAI 兼容族；其他接口通过实现 `LlmProvider` 接入" | 主文档、02 |
| MIN-13（`baseUrl` 类型） | 并入 R-9：QString | 04、03 |

---

## 附录 A：术语表

| 中文 | 英文 | 说明 |
| --- | --- | --- |
| 六边形架构 | Hexagonal Architecture | 用端口/适配器把业务核心与外部技术隔离 |
| 核心域 | Core Domain | 不含 I/O 的编排与状态层 |
| 端口 | Port | 核心域定义的抽象接口 |
| 适配器 | Adapter | 端口的具体实现（网络/协议/工具） |
| 组合根 | Composition Root | 唯一构造具体实现并注入的位置 |
| 值对象 | Value Object | 无身份、按值拷贝的数据结构 |
| 依赖倒置 | Dependency Inversion | 高层与低层都依赖抽象 |
| 编译防火墙 | pimpl | 私有数据只存在于实现文件 |
| ABI | Application Binary Interface | 已编译目标之间的二进制接口 |
| SSE | Server-Sent Events | 服务器推送事件，流式响应格式 |
| 终态 | Terminal State | 完成/失败/取消，三选一且只发生一次 |
| 协作式取消 | Cooperative Cancellation | 置标志，由任务在检查点自行退出 |
| 最小权限 | Least Privilege | 默认关闭高风险能力，按需显式开启 |
| 线程亲和 | Thread Affinity | QObject 属于创建它的线程 |

## 附录 B：分册索引

| 分册 | 内容 | 关键章节 |
| --- | --- | --- |
| [01 架构与 API](design/01-architecture_zh.md) | 分层、公共 API、集成方式、仅 QtCore、目录与验收 | §2 分层、§3 API、§4 集成、§5 头文件、§6 清单 |
| [02 协议适配](design/02-protocol_zh.md) | OpenAI/DeepSeek 字段、SSE 分帧、tool_calls 聚合、错误映射 | §2 端口、§4 默认值、§5 SSE、§7 错误 |
| [03 工具与配置](design/03-tools-config_zh.md) | 工具清单、端口、开关、安全、配置字段全集、测试矩阵 | §2 清单、§3 端口、§5 安全、§6 配置 |
| [04 Qt 异步与线程](design/04-qt-async_zh.md) | 信号清单、线程模型、流式合并、生命周期、Qt5 陷阱 | §2 事件、§3 线程、§4 流式、§6 生命周期 |

## 附录 C：事实口径（易变项）

| 项 | 值 | 备注 |
| --- | --- | --- |
| 目标 Qt | 5.12.6+ | C++11 |
| 构建套件（启用构建时） | VS 2026（MSVC v145）+ Qt 5.14.2 `msvc2017_64` | 当前**未编译验证** |
| 默认 baseUrl | `https://api.deepseek.com` | 可配置 |
| 默认模型 | `deepseek-flash` | `deepseek-chat` 为历史别名；以官方当前名为准 |
| 超时 | 连接 10 s / 空闲 120 s / 总时长关闭 | 字段见 03 §6.2 |
| 重试 | 默认 0 次 | 只给 `retryable`/`retryAfterMs` |
| 工具默认 | 4 个全关 | 围栏为空时文件/Shell 不可用 |
| 公开头 | 13 个 | 仅 QtCore |
| 私有文件命名 | 主文档 §11.1 为唯一口径 | `<Class>_p.h` / `AxonLog.h` / `OsInfoTool.*` 等（R-13） |
| CMake | 最低 3.16 | 顶层判断用 `CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR` |
| 密钥入口 | `ProviderConfig::setApiKey()` + `Client::setApiKey()` 运行期覆盖 | JSON 只写 `apiKeyEnv`；空密钥 → `ConfigMissingApiKey`（R-3） |
| SSE 上限 | 单层 1 MiB | 未分帧缓冲与单个事件同值（R-4） |
| 取消兜底 | `cancelFallbackMs=30000` | 核心域实现（R-12） |
| 版本 | 0.1.0（规划） | Apache-2.0 |
