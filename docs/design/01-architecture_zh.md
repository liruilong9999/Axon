# Axon 设计分册 01：六边形架构、公共 API 与集成方式

| 项 | 内容 |
| --- | --- |
| 分册编号 | 01 |
| 状态 | 已评审（阶段 1） |
| 作者 | architect（架构与集成设计） |
| 依赖分册 | [02 协议与多后端适配](02-protocol_zh.md)、[03 工具系统与配置](03-tools-config_zh.md)、[04 Qt 异步与线程](04-qt-async_zh.md) |
| 落地范围 | 阶段 2 的公共头文件、CMake 目标、目录结构；阶段 3～5 的 Tests/实现/Example 骨架 |

> 本分册只做设计，不含实现代码。文中的 C++ 片段均为**契约草案**（签名示意），用于锁定公共 API 形态与边界，不是可编译实现；精确签名以阶段 2 头文件与 02/03/04 分册为准。

---

## 1. 目标、约束与判据

### 1.1 设计目标

| 编号 | 目标 | 在本分册中的落点 |
| --- | --- | --- |
| G1 | 低侵入（Low-intrusion，低侵入）：存量 C++/Qt 软件以最少改动接入 | 第 4 章集成方式；第 3 章最小 API 面；不要求使用方改造现有架构 |
| G2 | 六边形架构（Hexagonal Architecture，六边形架构）、低耦合 | 第 2 章分层、端口、适配器、组合根与依赖规则 |
| G3 | 适配多种接口，默认 DeepSeek（OpenAI 兼容） | 端口 `LlmProvider` 与组合根默认实现；预设默认值见 3.3（字段全集归 03） |
| G4 | 提供操作系统识别、文件读写、Shell 执行等核心工具，可启用/禁用 | 第 7.2 节工具端口衔接；细节见 03 分册 |
| G5 | 配置由 example 维护、通过接口传入 | 3.3 节值对象注入；库不读文件、无全局配置、无单例 |
| G6 | 公开头文件只依赖 QtCore | 第 5 章允许/禁止清单、pimpl、ABI |
| G7 | 实现细节尽量放 `.cpp` | 第 5 章 pimpl；第 6 章文件清单 |
| G8 | 异步流式与异步事件处理 | 第 3.5 节状态机；第 7.3 节事件模型 |

### 1.2 硬约束（不可协商）

| 编号 | 约束 | 说明 |
| --- | --- | --- |
| C1 | Qt 5.12.6 及以上，C++11 | 不用 C++14/17 特性；避免 Qt6 已移除的 API |
| C2 | 公开头文件仅 `#include <QtCore/...>` | QtNetwork、QProcess（属 QtCore 但按 I/O 禁止）、QtGui/Widgets 一律只出现在 `.cpp` |
| C3 | 目标平台 Qt 5.12.6+ / C++11；启用构建时套件按 cpp-qt-style：VS 2026（MSVC v145）+ Qt 5.14.2 `msvc2017_64` 预编译包 | 不写 MSVC 专有扩展；`__declspec(dllexport)` 用宏封装。**当前无编译环境**，构建结论一律标注"未编译验证"，见 1.3 与 AGENTS.md |
| C4 | 不引入第三方依赖 | HTTP/SSE 用 QtNetwork；JSON 用 QtCore；不引入 cpr/curl/asio |
| C5 | 公共 API 不抛异常 | 错误以 `axon::Error` 返回或信号投递；异常在 `.cpp` 边界 `catch(...)` 收口 |
| C6 | 不编译、不执行 git 属于阶段 1 流程约束 | 阶段 1 只产出文档 |

### 1.3 阶段 1 无编译环境的风险声明

当前仓库只有文档与空骨架（各级 `CMakeLists.txt`、`Axon.pro` 均为空），本机**未编译验证**（阶段 1 不允许编译）。因此本分册所有"可编译性"结论均为**设计约束**，阶段 2 必须在有 Qt 5.12.6 环境时以真实构建验证；无环境时用静态检查（头文件扫描）替代，并在验收记录中显式标注"环境待补/未编译验证"，不得记为通过。

---

## 2. 六边形架构（Hexagonal Architecture）

### 2.1 分层总览

```mermaid
graph TD
    subgraph ROOT["组合根（Composition Root）"]
        CR["DefaultComposition<br/>唯一允许 new 适配器的地方"]
    end
    subgraph CORE["核心域（Core Domain）"]
        CL["Client 用例编排"]
        SE["Session 对话状态"]
        RQ["Request 生命周期与终态"]
        TL["工具调用循环"]
        CC["上下文压缩策略"]
        ER["错误模型与映射收口"]
    end
    subgraph PORT["端口（Port）"]
        LP["LlmProvider<br/>协议端口（公开）"]
        TP["Tool<br/>工具端口（公开）"]
        TR["IHttpTransport<br/>传输端口（内部）"]
    end
    subgraph ADAPTER["适配器（Adapter）"]
        OA["OpenAiCompatibleProvider<br/>（DeepSeek 为默认预设）"]
        NT["QtNetworkTransport"]
        BT["内置工具：OS 识别 / 文件读 / 文件写 / Shell"]
        EV["事件出口：Qt 信号"]
    end

    CR -->|构造并注入| CORE
    CR -->|构造并注入| ADAPTER
    CORE -->|调用| PORT
    ADAPTER -->|实现| PORT
    EV -.->|由核心域驱动发射| CORE
```

### 2.2 核心域（Core Domain）

核心域是**纯决策层**：只做编排、状态、策略与值变换，不碰 I/O，不依赖任何具体技术。

必须放在核心域的内容：

| 内容 | 理由 |
| --- | --- |
| `Client` 用例编排（创建会话、持有工具注册表、全局错误出口） | 业务用例，与技术无关 |
| `Session` 对话状态（消息序列、system 提示、上下文窗口） | 领域状态 |
| `Request` 生命周期与终态判定（`finished`/`failed`/`cancelled` 唯一性） | 状态机是领域不变量 |
| 工具调用循环（模型要求调用工具 → 执行 → 回填 → 再请求；上限 `maxToolRounds`） | 领域流程，不由适配器决定 |
| 上下文压缩策略（保留条数、触发阈值、压缩后的消息裁剪规则） | 纯策略计算 |
| 错误模型 `Error`/`ErrorCode` 与"哪类错误可重试"的判定 | 领域语义 |
| `Config` 值对象、`ChatMessage`/`Response`/`ToolCall` 等值类型 | 领域值对象 |
| 端口抽象 `LlmProvider`、`Tool` | 核心域定义接口、外部实现（依赖倒置） |

绝不允许出现在核心域的内容：

| 禁止项 | 若放进去的后果 |
| --- | --- |
| `QNetworkAccessManager`、`QNetworkReply`、HTTP/SSE 解析 | 核心域被网络库污染，无法离线单测 |
| `QProcess`、`QFile`、`QDir`、`QFileInfo`、`QSettings`、`QStandardPaths` | 核心域产生副作用，测试不可控，安全策略无法集中 |
| 环境变量读取、配置文件解析（文件 I/O 部分） | 破坏"配置由 example 维护"的注入约定 |
| 具体协议字段名（`chat/completions`、`choices`、`finish_reason` 字符串） | 协议细节泄漏，新增后端要改核心域 |
| 线程/事件循环原语（`QThread`、`QMutex`、`QEventLoop`） | 线程模型应集中在 04 §3 定义的内部机制里 |

核心域允许依赖：QtCore 的值类型（`QString`、`QByteArray`、`QJsonObject`、`QList`、`QHash`、`QVariant`）、C++11 标准库中不涉及 ABI 的部分（仅限 `.cpp` 内部使用），以及端口抽象。

### 2.3 端口（Port）

端口由**核心域定义**、由**适配器实现**，是依赖倒置（Dependency Inversion，依赖倒置）的支点。

| 端口 | 职责 | 公开性 | 实现者 |
| --- | --- | --- | --- |
| `LlmProvider` | 把一次对话请求（消息、工具清单、流式开关）发出去，异步回吐增量与终态 | **公开**（`include/Axon/LlmProvider.h`，QtCore-only） | 内置 OpenAI/DeepSeek 适配器；使用方可自行实现 |
| `Tool` | 单个工具的名称、说明、参数 JSON Schema 与执行；端口同步，异步性由执行器提供 | **公开**（`include/Axon/Tool.h`） | 内置工具（OS/文件/Shell）；使用方自定义工具 |
| `IHttpTransport` | HTTP 传输（发送、取消、读取字节流） | **内部**（`src/adapter/net/` 私有头） | `QtNetworkTransport`；仓库内测试用 `FakeHttpTransport`（命名以 02 分册为准） |

设计取舍：`IHttpTransport` 之所以不公开，是因为它把 HTTP 语义暴露给使用方，既扩大 ABI 面，也把"可替换网络实现"这一伪需求（QtNetwork 已足够）变成承诺。测试可替换性由仓库内测试直接包含私有头实现，不需要公开承诺。公开的可插拔点只保留一个：`LlmProvider`。

### 2.4 适配器（Adapter）

必须放在适配器的内容（只要涉及"外部世界"，一律下沉）：

| 适配器 | 位置 | 职责 |
| --- | --- | --- |
| `OpenAiCompatibleProvider`（DeepSeek 为默认预设） | `src/adapter/protocol/` | 请求体组装、响应体解析、SSE 增量解析、`tool_calls` 分片聚合、协议错误 → `ErrorCode` 映射（详见 02 分册） |
| `QtNetworkTransport` | `src/adapter/net/` | `QNetworkAccessManager` 生命周期、请求发送、流式读取、abort、TLS 错误识别 |
| 内置工具适配器 | `src/adapter/tools/` | 操作系统识别（`QSysInfo`）、文件读写（`QFile`）、Shell 执行（`QProcess`）、路径 jail；**策略判定在 `src/internal/`（`ToolPolicyImpl`/`ShellCommandGuard`），策略执行由 `ToolExecutor`（core）负责**（详见 03 分册与主文档 §11.1 R4 注记） |
| 事件出口 | `src/core/Request.cpp` 等 | 把核心域内部回调翻译成 Qt 信号，保证在 Client 所属线程发射 |

判断规则（一句话）：**只要代码里出现"网络、文件、进程、环境变量、系统信息"字样，它就不属于核心域。**

### 2.5 组合根（Composition Root）

组合根是**唯一允许 `new` 具体适配器**的地方，也是依赖关系"从抽象回到具体"的唯一接缝。

| 组合根 | 位置 | 职责 |
| --- | --- | --- |
| 库内默认组合根 | `src/composition/DefaultComposition.cpp` | 按 `Config` 构造 `QtNetworkTransport` + `OpenAiCompatibleProvider`，注入 `Client`；使用方传自定义 `LlmProvider` 时改为注入该实例 |
| 应用级组合根 | `lib/Example/common/ExampleConfig.cpp` | 读取 `config.json`、合并环境变量、`Config::fromJson` + `validate`，再调用 `Client::create`（配置归 example，库不读文件） |
| 测试组合根 | `lib/Tests/fake/` | 用 `FakeLlmProvider`/`FakeHttpTransport` 替换真实网络，实现离线可测 |

组合根规则：

- R1：`src/composition/` 是唯一允许 `#include` 适配器私有头的目录。
- R2：核心域 `src/core/` 只允许 `#include` 公开端口头 + 自己的私有头。
- R3：适配器不得 `#include` 其他适配器的私有头（协议适配器不认识 QtNetwork，只认识 `IHttpTransport` 端口）。
- R4：公开头文件不得 `#include` 任何 `src/` 下的头。
- R5：`Config` 只由组合根消费，核心域内部以不可变副本使用（`const Config &` 或值拷贝）。

### 2.6 依赖方向

```mermaid
graph LR
    COMP["组合根"] -->|依赖| CORE2["核心域"]
    COMP -->|依赖| ADP["适配器"]
    CORE2 -->|依赖| PORTS["端口（抽象）"]
    ADP -->|实现| PORTS
    style PORTS fill:#eef,stroke:#557
    style CORE2 fill:#efe,stroke:#575
```

单向依赖的含义：核心域编译期不需要 QtNetwork；适配器可替换而不改核心域；组合根变化（换后端）不影响其余两层。这条规则由第 5.5 节的自动守卫检查。

---

## 3. 公共 API 面

### 3.1 类型总表（阶段 2 公开头文件）

| 头文件 | 主要类型 | 性质 | 定义归属 |
| --- | --- | --- | --- |
| `Axon/Export.h` | `AXON_EXPORT` | 宏 | 01 |
| `Axon/Version.h` | `AXON_VERSION_*`、`version()` | 宏/函数 | 01 |
| `Axon/Types.h` | `MessageRole`、`ChatMessage`、`ToolCall`、`ToolSpec`、`ChatRequest`、`FinishReason`、`TokenUsage`、`Response` | 值对象 | 签名见 02；`ToolSpec` 唯一定义在此（R-1） |
| `Axon/Error.h` | `ErrorCode`、`Error` | 枚举/值对象 | **01 统一分配**（02/03 只补枚举项，不改结构） |
| `Axon/ProviderConfig.h` | `ProviderConfig`（含 DeepSeek 预设默认值） | 值对象 | 字段见 02/03 |
| `Axon/Config.h` | `Config`、`ContextConfig`、`ToolsConfig`、`LoggingConfig`、`LogLevel` | 值对象 | 字段见 03 §6.2 |
| `Axon/ToolPolicy.h` | `ToolPolicy`、`DangerousCommandPolicy` | 值对象 | 见 03 §5 |
| `Axon/Tool.h` | `Tool`、`ToolContext`、`ToolResult`、`ToolCallInfo`、`ToolApprovalHandler`、`ToolApprovalReply` | 端口/值对象 | 签名见 03；`ToolApprovalReply` 为 01 裁决新增（避免 `std::function` 进公开头） |
| `Axon/LlmProvider.h` | `LlmProvider`、`ILlmSink` | 纯虚端口 | 签名见 02 |
| `Axon/Client.h` | `Client` | QObject | 01 |
| `Axon/Session.h` | `Session` | QObject | 01 |
| `Axon/Request.h` | `Request`、`RequestOptions`、`Request::State` | QObject | 01（信号名与 04 对齐） |
| `Axon/Axon.h` | 汇总 include | 便利头 | 可选，非必须 |

`ToolRegistry` 不单列公开头：它作为内部组件存在，对外能力由 `Client` 直接暴露（`registerTool` / `unregisterTool` / `setToolEnabled` / `availableTools`，精确签名见 03 §3.4）。

公开面共 13 个头、3 个 QObject 类（`Client`/`Session`/`Request`）、2 组端口接口（`LlmProvider`+`ILlmSink`、`Tool`+`ToolApprovalHandler`）、约 12 个值类型/枚举。使用方只需认识 3 个 QObject 类加 `Config`、`Error`、`Tool` 三个类型即可完成接入，控制在"一屏能读完"的规模。

### 3.2 生命周期与所有权

```mermaid
sequenceDiagram
    participant APP as 应用（含 Example 组合根）
    participant CL as axon::Client
    participant SE as axon::Session
    participant RQ as axon::Request
    participant PR as LlmProvider 适配器
    participant TL as 内置工具适配器

    APP->>APP: 读 config.json + 环境变量 → Config
    APP->>CL: Client::create(config, parent, &error)
    CL-->>APP: Client*（失败返回 nullptr，error 带原因）
    APP->>SE: client->createSession()
    SE-->>APP: Session*（默认父对象为 Client）
    APP->>SE: session->send("你好", options)
    SE->>RQ: 创建 Request（默认父对象为 Session）
    RQ->>PR: sendChat(ChatRequest, sink)
    RQ-->>APP: started()（经事件队列投递，send 栈内不发）
    loop 流式增量
        PR-->>RQ: onContentDelta(片段)
        RQ-->>APP: delta(片段)
    end
    alt finish_reason = tool_calls
        RQ->>TL: execute(参数)
        TL-->>RQ: onFinished(ToolResult)
        RQ->>PR: 再次 sendChat（携带 tool 消息）
    end
    RQ-->>APP: finished(Response)
    RQ->>RQ: deleteLater()（终态后自动释放）
```

所有权规则：

| 对象 | 创建者 | 默认父对象 | 所有权归属 | 释放时机 |
| --- | --- | --- | --- | --- |
| `Client` | 应用（`Client::create`） | 传入的 `parent`（可为 `nullptr`） | 传入 parent 则随 parent；否则调用方负责 `delete` | 应用退出或显式删除 |
| `Session` | `Client::createSession` | `Client` | `Client` | Client 销毁时 |
| `Request` | `Session::send` | `Session` | `Session`；终态后自动 `deleteLater()` | 终态 + 事件循环一轮 |
| `Tool` | 应用 | 应用自定 | **应用**；内部注册表不拥有 | 应用自行管理（注销后再删除） |
| 工具注册表（内部 `ToolRegistry`） | `Client` | `Client` | `Client` | Client 销毁时 |
| 自定义 `LlmProvider` | 应用 | 应用自定 | **应用**（`Client` 不接管）；内置 provider 由 `Client` 拥有 | 应用保证 provider 生命周期长于 Client |

生命周期铁律：

- L1：`Client` 创建后**不迁移线程**；`moveToThread` 不受支持（Debug 下检测并告警，Release 下文档约定）。
- L2：`Session`、`Request` 与工具注册/开关接口只能在 `Client` 所属线程调用；跨线程调用属于使用方错误，库不静默排队（Debug 断言；Release 返回 `false`/空并记 warning，错误码 `ConfigInvalid`）。
- L3：`Request` 终态后不再发射任何信号；再次调用 `cancel()` 无效。
- L4：删除 `Request`（含 `deleteLater`）等价于取消；删除 `Client`/`Session` 会取消其下所有活动请求。
- L5：库内部不持有裸指针跨线程访问 QObject；跨线程只传值（`QString`、`Error`、`Response`）。

### 3.3 配置：值对象注入（库不读文件、无全局配置、无单例）

配置职责划分：

| 环节 | 归属 | 说明 |
| --- | --- | --- |
| 配置文件位置、格式、读取、环境变量合并、密钥来源 | **example（应用侧）** | `lib/Example/common/ExampleConfig.cpp` |
| JSON → `Config` 的纯值转换、默认值、校验、版本兼容、未知字段告警 | **库**（纯函数） | `Config::fromJson` / `Config::validate`，不做任何 I/O |
| 运行时参数消费 | 库内部 | 组合根按 `Config` 构造适配器 |

默认预设（G3）：DeepSeek 走 OpenAI 兼容接口，`baseUrl = https://api.deepseek.com`、`model = deepseek-flash`（`deepseek-chat` 等旧名是历史别名，仍可用；模型名是配置值不是协议常量，以官方当前模型名为准），密钥默认取环境变量 `DEEPSEEK_API_KEY` 后由 example 经 `setApiKey()` 注入（库不读环境变量）；默认值全集见 02 §4.1 与 03 §6.2。

契约草案（**字段全集、默认值与校验规则归 03 §6.2，本文只锁定承载方式**）：

```cpp
// Axon/Config.h（草案，结构与 03 §6.1 一致；非实现）
namespace axon {

struct Config {
    ProviderConfig provider;   // 后端：type/baseUrl/model/超时/extraBody/extraHeaders；apiKey 经 setApiKey() 注入
    ContextConfig  context;    // 上下文窗口与压缩阈值
    ToolsConfig    tools;      // 工具开关、围栏根目录、并发上限
    ToolPolicy     policy;     // 安全策略（危险命令、确认钩子等）
    LoggingConfig  logging;    // 日志级别与脱敏开关

    static Config deepSeekDefaults();                        // G3：默认后端（DeepSeek）默认值

    // 纯值转换：不读文件、不读环境变量；失败填充 error，未知/可忽略字段进 warnings
    static bool fromJson(const QJsonObject &json, Config *out,
                         Error *error, QStringList *warnings);

    bool validate(Error *error, QStringList *warnings) const; // 纯值校验
    QJsonObject toJson() const;                               // 诊断输出，apiKey 打码
};

} // namespace axon
```

应用侧（example）最小装配：

```cpp
// lib/Example/common/ExampleConfig.cpp（草案）
axon::Config loadConfig(const QString &path, axon::Error *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) { /* 填充 error，返回 deepSeekDefaults() */ }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();

    axon::Config config;
    QStringList warnings;
    if (!axon::Config::fromJson(root, &config, error, &warnings)) {
        return axon::Config::deepSeekDefaults();          // 解析失败即降级，不带半成品配置
    }
    config.provider.setApiKey(qEnvironmentVariable("DEEPSEEK_API_KEY")); // 密钥不进 JSON、不进仓库
    if (!config.validate(error, &warnings)) { /* 报告并降级 */ }
    return config;
}
```

为什么这样切：

- **库不读文件**：库在服务端/嵌入式/单元测试中同样可用，且"配置从哪来"是应用决策。
- **无全局配置、无单例**：多实例（同时连两个后端）、多线程、测试隔离都成立；单例会在 DLL 边界与卸载顺序上埋雷。
- **JSON 解析留在库内**：默认值、校验、版本迁移只有一份实现；example 只负责"文件 + 环境变量"，避免每个使用方各写一遍默认值。
- **密钥零泄漏**：`apiKey` 以 `ProviderConfig` 为唯一载体、经 `ProviderConfig::setApiKey()` 以值对象传递，`Client::setApiKey()` 仅做运行期覆盖（不落 JSON 字段、不打日志、`toJson()` 打码）；`apiKeyEnv` 只是变量名提示，库不读它。

### 3.4 错误模型

```cpp
// Axon/Error.h（草案，非实现）——01 统一分配枚举，02/03 只补枚举项
namespace axon {

enum class ErrorCode {
    NoError = 0,

    // 配置（字段级）
    ConfigUnsupportedVersion, ConfigInvalidType, ConfigInvalidValue, ConfigInvalidRange,
    ConfigMissingKey, ConfigInvalidWorkspaceRoot, ConfigUnknownProvider, ConfigMissingApiKey,
    ConfigInvalid,                 // 非字段级的整体非法（线程误用、消息配对错误等）

    // 鉴权与请求
    AuthFailed, QuotaExceeded, BadRequest, RateLimited, ServerError,

    // 传输与协议（02 §7.1）
    NetworkError, Timeout, ParseError, StreamInterrupted, AbnormalFinish,

    // 工具（03 §3.3）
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
    QString message;        // 面向人：中文、已脱敏，可直接展示
    QString detail;         // 面向诊断：服务端 error.type、异常文本等，已脱敏已截断
    QString fieldPath;      // 字段级错误的定位，如 tools.fileRead.maxBytes；其余为空
    int httpStatus = 0;     // 0 表示未拿到 HTTP 状态
    int retryAfterMs = 0;   // 服务端建议等待（Retry-After），0 表示未给出
    bool retryable = false; // 是否"值得重试"，不代表库会自动重试

    bool isError() const;      // code != NoError
    QString toString() const;  // "code|message|fieldPath"，供日志
};

} // namespace axon
```

规则：

- E1：错误只有一个载体——`Error`。公共 API 无异常、无 `bool` + `QString` 的土办法、无全局 `lastError()`；枚举数值不对外承诺（日志与测试打名称，不打数字）。
- E2：异常不穿透：每个 `.cpp` 公共边界 `try/catch(...)` 收口，映射为 `InternalError`；适配器内部异常映射为对应 `ErrorCode`（映射表见 02 §7.1、03 §3.3）。
- E3：`retryable` 按错误码给出（02 §7.1 的 `retryable` 列），不由适配器随手设置；是否真的重试由使用方决定（02 §7.4）。
- E4：请求级错误走 `Request::failed(Error)`；全局级错误（例如默认 provider 初始化失败）走 `Client::errorOccurred(Error)`。二者互不替代。
- E5：`message` 不含密钥、不含完整响应体；响应原文最多脱敏截断进 `detail`。
- E6：**取消不是错误**：取消走独立终态 `Request::cancelled()`，不进 `ErrorCode`（与 02 §2.1 的 `onCancelled()` 一致），避免污染错误统计与重试判断。

### 3.5 取消与超时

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

- 终态唯一：`finished` XOR `failed` XOR `cancelled`，只发一次（由核心域状态机保证，适配器重复回调被丢弃）。
- `cancel()` 语义：同步置位、异步中断底层连接；对外状态仍是运行中，直到终态；取消是独立终态 `cancelled()`，**不是** `ErrorCode`（与 02 §2.1 的 `onCancelled()` 对齐），且 `cancelled()` 之后不再有 `delta`。
- 取消/超时都会释放底层连接（`abort`），不留悬挂请求；`Client` 析构时统一取消。取消兜底由核心域计时，字段 `provider.cancelFallbackMs`（默认 30000，R-12），不复用空闲/总时长超时。

三层超时（**职责划分按 04 裁决**：连接/空闲由协议适配器实现，总时长由核心域 `Request` 实现并覆盖整个请求含工具循环。**默认值采纳 02 的在线经验**，理由见 02 §7.3）：

| 超时 | 语义（不得重叠） | 默认值 | 重置条件 | 实现位置 | 命中错误码 |
| --- | --- | --- | --- | --- | --- |
| 连接超时 | 请求发出 → 收到响应头 | 10 s | 不重置 | 适配器 | `Timeout`（`detail` 标注 connect） |
| 空闲超时 | 上一次收到数据 → 下一个字节 | **120 s** | 每收到任意字节（含 `: keep-alive` 注释） | 适配器 | `Timeout`（`detail` 标注 idle + 距上次字节毫秒数） |
| 总时长 | 请求发出 → 终态（含多轮工具） | 0（关闭） | 不重置 | 核心域 `Request` | `Timeout`（`detail` 标注 total） |

空闲超时不得取小值：思考模式下首 token 可能等待数分钟，且多数第三方 OpenAI 兼容网关（vLLM/Ollama/自建反代）不发 `: keep-alive`，30 s 级空闲超时会把合法长等待误判为断流。**字段名与默认值最终以 03 §6.2 为准**：`connectTimeoutMs`（10 s，连接+响应头）、`streamIdleTimeoutMs`（120 s，无字节空闲）、`requestTimeoutMs`（0 = 关闭，作为总时长上限覆盖含工具循环的整轮请求）。三者语义互不重叠。

### 3.6 最小使用片段（契约示意，非实现）

```cpp
// 存量 Qt 工程中接入 Axon 的最小路径（草案）
axon::Config config = loadConfigFromFile("axon.json", &error);   // example 侧
if (error.isError()) { qWarning() << error.toString(); return; }

axon::Client *client = axon::Client::create(config, this, &error);
if (nullptr == client) { qWarning() << error.toString(); return; }

client->setToolEnabled(QString("os_info"), true);                // 默认全关，显式启用

axon::Session *session = client->createSession();
axon::Request *req = session->send(QString::fromUtf8("介绍一下这个项目"));
// started 经事件队列投递（R-6），send 后立即 connect 不会丢

connect(req, &axon::Request::delta,  this, [](const QString &t) { /* 追加到界面 */ });
connect(req, &axon::Request::finished, this, [](const axon::Response &r) { /* 收尾 */ });
connect(req, &axon::Request::failed,  this, [](const axon::Error &e) { /* 展示 e.message */ });
connect(req, &axon::Request::cancelled, this, [] { /* 恢复按钮状态 */ });
```

> 风格约定：源码统一 UTF-8 无 BOM、`/utf-8` 编译；字符串一律 `QString`，**禁止 `QStringLiteral`**（cpp-qt-style 硬规则）；成员变量 `m_`/`m_p` 前缀，pimpl 指针因 `Q_DECLARE_PRIVATE` 的要求保留 Qt 惯用的 `d_ptr` 命名。

---

## 4. 集成方式

### 4.1 四条集成路径

| 路径 | 适用场景 | 侵入度 | 是否需要安装 | 本阶段态度 |
| --- | --- | --- | --- | --- |
| `add_subdirectory` | 源码同仓/子模块，存量工程已用 CMake | 最低 | 否 | **主推** |
| `FetchContent` | 存量工程用 CMake，希望一条命令拉源码 | 低 | 否 | **主推** |
| `find_package` + 安装导出 | 公司内网预编译交付、多个工程复用 | 中 | 是 | 提供，阶段 2 落地 |
| qmake（`.pro`） | 纯 qmake 存量工程 | 低 | 否 | 阶段 2 不承诺（见 8.3 否决项） |

### 4.2 add_subdirectory

```cmake
# 使用方 CMakeLists.txt（草案）
set(AXON_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(AXON_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/Axon/lib Axon)     # 构建入口在 lib/
target_link_libraries(my_app PRIVATE Axon::Axon)
```

要点：

- 构建入口是 `lib/CMakeLists.txt`（不是仓库根），因此子目录要指到 `lib`。
- 必须提供 `AXON_BUILD_TESTS`、`AXON_BUILD_EXAMPLES` 两个缓存开关，默认按顶层项目判断（`CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR`，最低 CMake 3.16，不用 3.21 的 `PROJECT_IS_TOP_LEVEL`）：作为子目录时不构建测试与示例（低侵入的关键，避免给使用方塞进 QtTest 依赖）。
- 目标命名固定为 `Axon`，别名 `Axon::Axon`，使用方只认别名。

### 4.3 FetchContent

```cmake
include(FetchContent)
FetchContent_Declare(axon
    GIT_REPOSITORY https://example.invalid/Axon.git
    GIT_TAG        v0.1.0
    SOURCE_SUBDIR  lib)          # 需要 CMake 3.18+
FetchContent_MakeAvailable(axon)
target_link_libraries(my_app PRIVATE Axon::Axon)
```

兼容 CMake 3.14～3.17（`SOURCE_SUBDIR` 不可用）的写法：

```cmake
FetchContent_GetProperties(axon)
if(NOT axon_POPULATED)
    FetchContent_Populate(axon)
    add_subdirectory(${axon_SOURCE_DIR}/lib ${axon_BINARY_DIR})
endif()
```

### 4.4 静态库 / 动态库

| 模式 | 默认 | 说明 |
| --- | --- | --- |
| 静态库（`STATIC`） | **默认** | 低侵入最省事：无运行时 DLL 分发、无导出符号问题；代价是每个使用方各编一份 |
| 动态库（`SHARED`） | 可选 `-DAXON_SHARED=ON` 或 `BUILD_SHARED_LIBS=ON` | 需要 `AXON_EXPORT` 导出、符号可见性控制、ABI 承诺（见 5.4） |

```cmake
cmake_minimum_required(VERSION 3.16)           # 最低 3.16（R-13）
add_library(Axon ${AXON_SOURCES})
add_library(Axon::Axon ALIAS Axon)
target_link_libraries(Axon PUBLIC Qt5::Core PRIVATE Qt5::Network)
target_compile_definitions(Axon PRIVATE AXON_BUILDING_LIBRARY)
```

- `Qt5::Core` 必须是 `PUBLIC`：公开头文件用到 QtCore 类型。
- `Qt5::Network` 是 `PRIVATE`：不出现在公开头。但**静态库**的 PRIVATE 依赖不会自动传播，需补 `$<LINK_ONLY:Qt5::Network>` 到 `INTERFACE`（或对使用方文档说明），否则使用方链接失败——这是集成最常见的坑，见 4.8。
- Windows 下动态库需 `AXON_EXPORT` 展开为 `__declspec(dllexport/dllimport)`；非 Windows 用 `__attribute__((visibility("default")))` 并配合 `-fvisibility=hidden`。

### 4.5 find_package 安装与导出

```cmake
# 使用方
find_package(Axon 0.1 CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE Axon::Axon)
```

安装布局：

```txt
<prefix>/
├─ include/Axon/                公开头文件（仅 QtCore 依赖）
└─ lib/cmake/Axon/
   ├─ AxonConfig.cmake          含 find_dependency(Qt5 COMPONENTS Core)
   ├─ AxonConfigVersion.cmake   版本兼容策略：同主版本兼容
   └─ AxonTargets.cmake         导出目标 Axon::Axon
```

要点：

- `AxonConfig.cmake` 必须 `find_dependency(Qt5 5.12 COMPONENTS Core)`；动态库再补 `Network`（静态库已通过 `$<LINK_ONLY:...>` 表达）。
- 导出时用 `install(TARGETS Axon EXPORT AxonTargets ...)` + `install(EXPORT ...)`，路径用 `$<INSTALL_INTERFACE:include>`。
- 版本兼容：主版本不同即不兼容（`AnyNewerVersion` 仅在 0.x 内部使用，1.0 后改 `SameMajorVersion`）。
- 不导出内部目标、不导出私有头；`src/` 目录不安装。

### 4.6 QObject 父子与线程亲和

| 规则 | 内容 |
| --- | --- |
| 亲和线程 | `Client` 属于创建它的线程；**不设网络 worker 线程**：provider 与 `QNetworkAccessManager` 都在 `Client` 线程内事件驱动（02 §2.3），库内唯一自管的线程是"每 Client 一个工具线程池"（03 §7.1、04 裁决） |
| 父子关系 | 使用方给 `Client::create` 传 `parent` 即纳入 Qt 对象树，随窗口/应用对象销毁；不传则调用方 `delete` |
| 信号线程 | `Client`/`Session`/`Request` 的所有信号都在 `Client` 所属线程发射；同线程连接为直连，使用方 UI 代码无需 `QueuedConnection` |
| 跨线程调用 | 禁止。需要从工作线程发起请求时，用 `QMetaObject::invokeMethod(client, ..., Qt::QueuedConnection)` 回到 Client 线程，再由该线程 `send` |
| 线程迁移 | 不支持 `moveToThread`；Debug 构建检测到迁移会告警 |
| 对象树与析构顺序 | 先删 `Session`/`Request` 再删 `Client` 不是必需（父子自动）；但自定义 `LlmProvider` 必须比 `Client` 活得久 |

### 4.7 普通 Qt 项目的最小接入步骤

1. **引入**：`add_subdirectory`/`FetchContent`（或 `find_package`），链接 `Axon::Axon`，确认工程已 `find_package(Qt5 COMPONENTS Core)`（动态库还需 `Network`）。
2. **准备配置**：在 example/应用侧读 `axon.json`（或用代码直接填 `Config`），密钥从环境变量或用户输入取；调用 `Config::fromJson` + `validate`。
3. **创建客户端**：`Client::create(config, parent, &error)`；失败即展示 `error.message` 并中止，不留半初始化状态。
4. **启用工具**（可选）：`client->setToolEnabled(QString("os_info"), true)`；文件写与 Shell 默认关闭，需显式开启并配置策略。
5. **发起请求**：`session->send(...)`，连接 `delta`/`finished`/`failed`/`cancelled` 四个信号；`Request` 终态自动释放，使用方不 `delete`。
6. **收尾**：应用退出时随 `parent` 自动析构；如需提前释放，`delete client` 会取消全部在途请求。

最小改动承诺：存量工程只需加 3 行 CMake、1 个配置加载函数、1 处 `create` 与 1 处 `send`，不必改造现有架构（不强制引入事件总线、不强制替换消息循环）。

### 4.8 集成失败模式

| 现象 | 原因 | 处置 |
| --- | --- | --- |
| 链接报 `QNetworkAccessManager` 未定义 | 静态库 PRIVATE 依赖未传播 | 库侧加 `$<LINK_ONLY:Qt5::Network>`；使用方兜底 `find_package(Qt5 COMPONENTS Network)` |
| 头文件找不到 `QtCore/QObject` | 未链接 `Qt5::Core` 或未 `find_package` | 库以 `PUBLIC Qt5::Core` 表达依赖 |
| Windows 下大量未导出符号 | 动态库缺 `AXON_EXPORT` | 统一用导出宏；`WINDOWS_EXPORT_ALL_SYMBOLS` 不作为方案 |
| `QObject::connect` 运行时报"无此信号" | 使用方只拿到前置声明或版本不匹配 | 公开头必须完整声明 `Q_OBJECT` 类；版本宏校验 |
| 信号在错误线程触发导致界面崩溃 | 使用方跨线程直接调 API | 文档 + Debug 断言；统一走 `invokeMethod` 回投 |
| 首次请求卡住直到（空闲/连接）超时 | 代理/TLS 后端缺失 | 错误码 `NetworkError`/`Timeout` 明确区分；Example 提供连通性自检 |

---

## 5. 公开头文件只允许 QtCore

### 5.1 允许清单

| 允许的 QtCore 头/类型 | 用途 |
| --- | --- |
| `<QtCore/QObject>`、`<QtCore/qobjectdefs.h>` | 信号槽、`Q_OBJECT`、`Q_DECLARE_METATYPE` |
| `<QtCore/QString>`、`<QtCore/QStringList>` | 文本与列表 |
| `<QtCore/QByteArray>` | 二进制/编码数据（如工具返回值） |
| `<QtCore/QJsonObject>`、`<QtCore/QJsonValue>`、`<QtCore/QJsonArray>` | 工具参数与 JSON 载体 |
| `<QtCore/QList>`、`<QtCore/QVector>` | 消息与工具调用列表 |
| `<QtCore/QHash>`、`<QtCore/QMap>` | 工具开关表、附加头 |
| `<QtCore/QVariant>` | 元类型擦除（`qRegisterMetaType` 场景） |
| `<QtCore/QMetaType>` | 跨线程信号所需的类型注册 |
| `<QtCore/QDateTime>` | 消息时间戳 |
| `<QtCore/QUrl>` | baseUrl 表示 |
| `<QtCore/QSharedPointer>`、`<QtCore/QScopedPointer>` | pimpl 与共享值 |
| `<QtCore/QtGlobal>` | `Q_DECLARE_FLAGS`、`Q_UNUSED` 等 |
| `<QtCore/QExplicitlySharedDataPointer>` | 值类型隐式共享（如 `ChatMessage`） |

**include 预算（N-02 裁决，统一口径）**：每个公开头直接 include 的 Qt 模块头 **≤ 6 个**，
按 include-what-you-use 执行——只 include 真正用到的头，**不得为凑数删除必要的 include**，
也不得以"预算内"为由堆砌无关头。04 分册 §1.2 的旧"≤4"由此同步放宽为 ≤6（04 由异步分册维护者改）。

### 5.2 禁止清单

| 禁止 | 替代写法 |
| --- | --- |
| `QtNetwork/*`（`QNetworkAccessManager`、`QNetworkReply`、`QSslError`） | 只出现在 `src/adapter/net/` 的 `.cpp` 与私有头 |
| `QProcess`（属 QtCore，但属 I/O） | 只出现在 `src/adapter/tools/ShellExecTool.cpp` |
| `QFile`、`QDir`、`QFileInfo`、`QSettings`、`QStandardPaths`、`QSaveFile` | 文件 I/O 在 example 或工具适配器 |
| `QThread`、`QMutex`、`QWaitCondition`、`QSemaphore`、`QEventLoop` | 线程细节在 04 §3 定义的内部实现里，公开头不出现 |
| `QtGui/*`、`QtWidgets/*`、`QtQuick/*` | 库不依赖界面模块；界面由使用方决定 |
| `QTcpSocket`/`QLocalSocket`/`QUdpSocket` | 传输只在适配器内部 |
| STL 容器与 `std::function` 出现在公开签名 | 用 Qt 容器与纯虚回调接口；`std::function` 的 ABI 在 MSVC 下不可控 |
| 任何 `src/` 下的私有头 | 公开头必须自洽（standalone） |

### 5.3 pimpl 写法与理由

```cpp
// Axon/Client.h（草案）
#include <QtCore/QObject>
#include <QtCore/QScopedPointer>
#include "Axon/Export.h"

namespace axon {

class ClientPrivate;
class Session;
class Tool;
class LlmProvider;
class Config;
class Error;
class ToolApprovalHandler;

class AXON_EXPORT Client : public QObject
{
    Q_OBJECT
    Q_DISABLE_COPY(Client)
    Q_DECLARE_PRIVATE(Client)

public:
    static Client *create(const Config &config,
                          QObject *parent = nullptr,
                          Error *error = nullptr);
    static Client *createWithProvider(const Config &config,
                                      LlmProvider *provider,   // 自定义后端，所有权归调用方
                                      QObject *parent = nullptr,
                                      Error *error = nullptr);
    ~Client() override;

    Session *createSession(QObject *parent = nullptr);
    const Config &config() const;

    // 工具能力：转发给内部注册表（签名以 03 §3.4 为准）
    bool registerTool(Tool *tool, Error *error = nullptr);
    bool unregisterTool(const QString &name, Error *error = nullptr);
    bool setToolEnabled(const QString &name, bool enabled);

signals:
    void errorOccurred(const axon::Error &error);

private:
    explicit Client(QObject *parent);
    QScopedPointer<ClientPrivate> d_ptr;
};

} // namespace axon
```

理由：

1. **ABI 隔离**：私有数据放 `.cpp`，加字段不改变公开类布局；`Config` 之外的公开类都走 pimpl。
2. **依赖隔离**：`QNetworkAccessManager`、`QProcess` 等类型不出现在公开头，使用方编译单元不会被动拉入 QtNetwork。
3. **编译时间**：公开头只 include 少量 QtCore 头（预算 ≤6，见 §5.1），使用方改内部实现不触发全量重编。
4. **强制边界**：私有头只存在于 `src/`，想"顺手 include 内部实现"的路径被物理阻断。
5. **Qt 惯例**：`Q_DECLARE_PRIVATE`/`Q_D` 是 Qt 自身做法，`moc` 与信号槽不受影响。

实现侧（`.cpp`）标准形态：

```cpp
// src/core/Client.cpp（草案）
class ClientPrivate
{
public:
    explicit ClientPrivate(Client *q) : q_ptr(q) {}
    Client *q_ptr;
    Config config;
    QScopedPointer<ToolRegistry> tools;   // 内部注册表
    // 私有实现：provider、线程与事件投递、超时器、上下文压缩策略等
};
```

端口类（`LlmProvider`、`Tool`、`ILlmSink`）**不用 pimpl**：`LlmProvider`/`Tool` 是纯虚接口，由使用方或内置适配器实现，头文件里只有虚函数声明与虚析构；`ILlmSink` 是核心域实现、适配器调用的回调接口，继承 `QObject` 仅为了作为队列投递的上下文对象（见 02 §2.1），同样不藏实现。

### 5.4 ABI 稳定考虑与承诺边界

| 类别 | 承诺 | 说明 |
| --- | --- | --- |
| pimpl 类（`Client`/`Session`/`Request`） | 同一主版本内 ABI 稳定 | 不新增/删除/重排虚函数（这些类不设计为可继承，无 public 虚函数） |
| 纯虚端口（`LlmProvider`/`ILlmSink`/`Tool`/`ToolApprovalHandler`） | 接口一旦发布，同主版本内不增删纯虚函数 | 增虚函数会破 vtable；需要扩展时加新接口（如 `Tool2`）或走"可选能力查询" |
| 值类型（`Config`/`Error`/`ChatMessage`/`Response`/`ToolResult`） | **不承诺跨版本二进制兼容** | 加字段即变布局；使用方须用同版本头重编（源码集成模式下无成本） |
| 符号可见性 | 默认隐藏，仅 `AXON_EXPORT` 导出 | 减少符号冲突，降低与其他 Qt 库打架概率 |
| 版本信息 | `AXON_VERSION` 宏 + `axon::version()` | 使用方可运行期校验 |
| 内联/模板 | 公开头内不写实现（`inline` 仅限平凡访问器）；**例外**：端口基类的纯虚析构可内联（`virtual ~LlmProvider() = default;`，R-13）；pimpl 类析构必须在 `.cpp` 定义 | 保证行为随库更新，同时不破坏 pimpl 所需完整类型 |

结论：**源码集成（add_subdirectory/FetchContent）是主推路径，ABI 承诺是"动态库模式下的尽力而为"**，不承诺跨主版本二进制兼容。这条要在 README 与 AGENTS.md 中显式写出，避免使用方误解。

### 5.5 自动守卫（阶段 2 落地，防止约束腐化）

| 守卫 | 做法 | 失败即阻断 |
| --- | --- | --- |
| 公开头仅 QtCore | CMake 脚本扫描 `include/Axon/*.h` 中的 `#include <Qt*`，只允许 `QtCore` | 是 |
| 公开头自洽 | 每个公开头单独作为一个 TU 编译（`check_header_self_contained`） | 是 |
| 核心域无 I/O | `src/core/**` 禁止出现 `QtNetwork`、`QProcess`、`QFile`、`QDir`、`QSettings`、`QStandardPaths` 的 include（只允许公开端口头与自身私有头） | 是 |
| 适配器不互引 | `src/adapter/protocol` 不得 include `src/adapter/net` 私有头 | 是 |
| 异常收口 | 人工评审 + 公共函数 `noexcept` 标注检查 | 评审项 |

这些检查以可执行形式存在：脚本 `lib/Axon/cmake/CheckPublicHeaders.cmake`（由 `AxonGuards` 目标与 CTest 用例 `axon_public_headers` 共用），自包含由 CMake 的 `AxonHeaderHygiene` 目标逐头单独编译，使"仅 QtCore"从文档口号变成可执行约束。

---

## 6. 阶段 2 目录与文件清单

阶段标注：②接口骨架、③Tests、④实现、⑤Example。阶段 2 只创建标 ② 的文件（含空实现桩），其余按阶段推进。

```txt
lib/
├─ CMakeLists.txt                            ②  构建入口：选项、子目录、安装导出
├─ Axon.pro                                  -  qmake 占位（阶段 2 不动，见 8.3）
├─ Axon/
│  ├─ CMakeLists.txt                         ②  目标 Axon + 别名 Axon::Axon + 守卫脚本挂载
│  ├─ cmake/CheckPublicHeaders.cmake         ②  公开头/分层守卫脚本（AxonGuards 与 CTest 共用）
│  ├─ include/Axon/                          ②  公开头（仅 QtCore，共 13 个）
│  │  ├─ Export.h                                导出宏
│  │  ├─ Version.h                               版本宏与 version()
│  │  ├─ Types.h                                 MessageRole/ChatMessage/ToolCall/ToolSpec/ChatRequest/FinishReason/TokenUsage/Response（02；ToolSpec 唯一在此）
│  │  ├─ Error.h                                 ErrorCode / Error（01 统一分配）
│  │  ├─ ProviderConfig.h                        后端与网络参数（02/03）
│  │  ├─ Config.h                                Config + ContextConfig/ToolsConfig/LoggingConfig（03）
│  │  ├─ ToolPolicy.h                            ToolPolicy / DangerousCommandPolicy（03）
│  │  ├─ Tool.h                                  Tool/ToolContext/ToolResult/ToolCallInfo/ToolApprovalHandler/ToolApprovalReply（03；ToolSpec 在 Types.h）
│  │  ├─ LlmProvider.h                           LlmProvider / ILlmSink（02）
│  │  ├─ Client.h  Session.h  Request.h          Client / Session / Request（pimpl，01）
│  │  └─ Axon.h                                  汇总 include（便利）
│  └─ src/
│     ├─ composition/DefaultComposition.cpp/.h  ④  唯一允许 new 适配器的 TU
│     ├─ core/                               ④  核心域实现
│     │  ├─ Client.cpp  Session.cpp  Request.cpp  ToolContext.cpp
│     │  ├─ Conversation.cpp/.h  ToolLoop.cpp/.h  ContextCompactor.cpp/.h
│     │  ├─ ToolExecutor.cpp/.h  Config.cpp  Error.cpp  LlmProvider.cpp  ProviderConfig.cpp
│     │  └─ private/Client_p.h  Session_p.h  Request_p.h  ToolContext_p.h  ToolRegistry.h
│     ├─ adapter/protocol/                   ④  协议适配器（详见 02）
│     │  ├─ OpenAiCompatibleProvider.cpp/.h  SseParser.cpp/.h
│     │  ├─ JsonCodec.cpp/.h
│     │  └─ ErrorMapper.cpp/.h
│     ├─ adapter/net/                        ④  传输适配器（内部端口实现）
│     │  ├─ IHttpTransport.h                     内部端口（私有）
│     │  └─ QtNetworkTransport.cpp/.h
│     ├─ adapter/tools/                      ④  内置工具（详见 03）
│     │  ├─ OsInfoTool.cpp/.h  FileReadTool.cpp/.h
│     │  ├─ FileWriteTool.cpp/.h  ShellExecTool.cpp/.h
│     │  └─ PathGuard.cpp/.h
│     └─ internal/                           ④  内部基础设施（纯 QtCore、无 I/O；元类型注册在 core/Client.cpp 的 registerAxonMetaTypes，无 MetaTypes.*）
│        ├─ AxonLog.cpp/.h  ThreadCheck.cpp/.h
│        ├─ Version.cpp
│        └─ ToolPolicyImpl.cpp/.h  ShellCommandGuard.cpp/.h   领域策略：ToolExecutor（core）直用；adapter/tools/ToolPolicyImpl.h 为测试契约转发头（R4）
├─ Tests/                                    ③  QtTest 单元测试
│  ├─ CMakeLists.txt                             每个 tst_*.cpp 一个目标 + add_test
│  ├─ tst_config.cpp  tst_error.cpp  tst_sse.cpp  tst_request_state.cpp
│  ├─ tst_tools_file.cpp  tst_tools_shell.cpp  tst_tool_policy.cpp  tst_async.cpp  tst_approval.cpp
│  ├─ fake/FakeLlmProvider.cpp/.h  FakeHttpTransport.cpp/.h  FakeTool.cpp/.h  FakeApprovalHandler.cpp/.h
│  └─ consumers/addsub  consumers/findpkg        A9 消费者样例（独立工程，不参与主构建）
└─ Example/                                  ⑤  示例（应用级组合根）
   ├─ CMakeLists.txt
   ├─ common/ExampleConfig.cpp/.h                 读 config.json + 环境变量 → Config
   ├─ Chat/main.cpp                               流式与非流式对话
   ├─ Tool/main.cpp                               工具注册、启用/禁用
   ├─ ToSoftware/main.cpp                         存量软件接入最小样例
   ├─ Harness/main.cpp                            联调宿主（可接 FakeBackend 离线跑）
   └─ config.example.json                         配置样例（密钥留空，指向环境变量）
```

补充约定：

- 公开头按领域分组（`Types.h`/`Config.h`/`Tool.h`），文件名与主要类型对应，不强制"一类型一头"。
- 私有头统一后缀 `_p.h`，只允许被同目录或上层 `composition/` 引用。
- `src/internal/` 不暴露给适配器以外；工具适配器需要日志时用 `internal/AxonLog.h`。
- 测试与示例**不得** include `src/` 之外的东西；`FakeLlmProvider`/`FakeHttpTransport` 属于仓库内测试资产，随 Tests 目录存在。
- 文件级清单以主文档 §11.1 为唯一口径（02 §10、03 的文件提及仅作上下文）；本文只锁定目录分层与阶段归属。
- 公开头/分层守卫脚本在 `lib/Axon/cmake/CheckPublicHeaders.cmake`（②），**不在** `lib/Tests/`；Tests 目录只放测试与 A9 消费者样例（`consumers/`）。

---

## 7. 与协议端口、工具端口、异步事件模型的衔接

### 7.1 协议端口（`LlmProvider`）衔接

核心域对协议的**全部认知**只有三件事：发一次请求、收增量、收终态。具体字段、SSE 帧、错误码映射都在 02 分册。

```mermaid
graph LR
    CORE["核心域 Request/ToolLoop"] -->|ChatRequest 值对象| LP["LlmProvider 端口"]
    LP -->|"回调：onStreamStarted / onContentDelta / onToolCalls / onFinished / onError / onCancelled"| CORE
    LP -->|内部调用| TR["IHttpTransport 内部端口"]
    TR -->|实现| NET["QtNetworkTransport"]
    OAI["OpenAiCompatibleProvider（DeepSeek 默认）"] -->|实现| LP
```

契约义务（核心域对 provider 的假设，02 必须满足）：

| 编号 | 义务 | 违反后果 |
| --- | --- | --- |
| P1 | 异步非阻塞：`sendChat` 立即返回 `requestId`，结果走 `ILlmSink` 回调 | 阻塞 UI 线程 |
| P2 | 回调投递到 `Client` 所属线程（以 sink 为 context object 的队列投递） | 跨线程触碰 QObject，崩溃风险 |
| P3 | 终态唯一：`onFinished` XOR `onError` XOR `onCancelled`，只调一次 | 状态机错乱，重复信号 |
| P4 | 支持取消：`cancel(id)` 后不得再回调 `onContentDelta` | 已取消请求仍在刷界面 |
| P5 | 不抛异常；协议错误映射为 `Error`（02 §7.1） | 异常穿透公共 API |
| P6 | 不自行执行工具：只把聚合完成的 `tool_calls` 交回核心域 | 破坏工具策略与安全边界 |

### 7.2 工具端口（`Tool`）衔接

```mermaid
sequenceDiagram
    participant RQ as Request（核心域）
    participant REG as ToolRegistry
    participant POL as ToolPolicy
    participant T as Tool 实现（适配器）

    RQ->>REG: 取启用中的工具清单（name/description/schema）
    RQ->>RQ: 组装进 ChatRequest.tools
    Note over RQ: 模型返回 finish_reason=tool_calls
    RQ->>REG: find(name)
    REG-->>RQ: Tool* 或 ToolNotFound
    RQ->>POL: 校验参数与安全策略
    alt 被拒绝
        POL-->>RQ: ToolPolicyDenied
        RQ->>RQ: 以 tool 消息回填错误，继续对话
    else 允许
        RQ->>T: execute(arguments, context, &result, &error)
        T-->>RQ: true + ToolResult / false + Error
        RQ->>RQ: 回填 tool 消息，发起下一轮（maxToolRounds 内）
    end
```

衔接要点：

- **工具是纯执行器**：不发起下一轮请求，不做对话编排，不知道模型存在（编排归核心域，安全归 `ToolPolicy`）。
- **启用/禁用是核心域状态**：内部注册表维护可用集合，对外由 `Client::setToolEnabled` 暴露；未启用的工具**不进入** `ChatRequest.tools`（不暴露给模型），模型若强行返回该工具名 → `ToolDisabled`，回填错误消息而不是崩溃。
- **默认全关**：Shell、文件写默认禁用；文件读、OS 识别也默认禁用（显式启用），符合最小权限（Least Privilege，最小权限）。
- **端口同步、执行器异步**：`Tool::execute` 在**工具线程**内同步执行（允许阻塞，禁止碰 UI），线程池、并发上限、超时与取消由执行器的调度层统一处理；结果与事件回到 Client 线程（见 03 §7）。
- **循环上限**：`maxToolRounds`（默认 5）用尽 → `ToolLoopExceeded`，避免模型与工具互相踢皮球。

### 7.3 异步事件模型

```mermaid
sequenceDiagram
    participant APP as 使用方（UI 线程）
    participant CL as Client（所属线程）
    participant SE as Session
    participant RQ as Request
    participant PR as LlmProvider 适配器

    APP->>CL: Client::create（在 Client 线程创建）
    APP->>SE: createSession / send
    SE->>RQ: 构造 Request
    RQ->>PR: sendChat（异步，立即返回）
    RQ-->>APP: started()（Client 线程，经事件队列投递；send 栈内不发）
    loop 流式增量
        PR-->>RQ: onContentDelta 回调（Client 线程）
        RQ-->>APP: delta(text)
    end
    PR-->>RQ: onFinished / onError / onCancelled
    RQ-->>APP: finished(Response) 或 failed(Error) 或 cancelled()
    RQ->>RQ: deleteLater()
```

> 线程裁决（04 §3）：**不设网络线程**，内置 provider 与 `QNetworkAccessManager` 都在 Client 线程内事件驱动（QNAM 每 provider 一个、惰性创建）；库内唯一自管线程是工具线程池。对外只承诺"事件在 Client 所属线程到达"。

铁律（01 定契约与命名，04 给线程与顺序实现）：

公开信号清单（签名权威在 04 §2.2）：`started()`、`delta(const QString &)`、`toolCallStarted(const QString &callId, const QString &toolName)`、`toolCallFinished(const QString &callId, const axon::ToolResult &result, const axon::Error &error)`（`error.code == NoError` 表示成功）、`toolApprovalRequested(const axon::ToolCallInfo &)`（归属 `Request`，01 裁决）、`finished(const axon::Response &)`、`failed(const axon::Error &)`、`cancelled()`；`Client::errorOccurred(const axon::Error &)` 只承载全局级错误。

- A0：工具类信号挂在 `Request` 上（一次请求内的调用，挂 `Client` 会丢上下文）。工具确认的**应答通道不走信号**：由注册在 `Client` 上的 `ToolApprovalHandler` 答复（03 §5.5）；未注册 handler 而策略要求确认时按拒绝处理（fail-closed）。
- A1：所有公开信号都在 `Client` 所属线程发射，使用方无需自己切线程。
- A2：`delta` 只在流式模式发；非流式模式只有终态 `finished`（携带完整 `Response`），两条路径共用同一套解析与终态逻辑。
- A3：终态唯一且只发一次；终态后自动 `deleteLater`，使用方持有裸指针仅在终态前有效。
- A4：不在持锁状态下回调使用方代码（避免使用方在槽里 `delete` 导致死锁/重入）。
- A5：信号参数全部是值类型（`QString`、`Error`、`Response`），不传内部指针；跨线程连接需要 `qRegisterMetaType` 的注册在 `Client::create` 内完成（幂等）。
- A6：流式增量由核心域合并后再发信号（04 §4.3：16 ms 窗口 / 满 8 KiB 立即冲刷 / finished、failed 前强制冲刷、cancelled 丢弃待发增量）；更复杂的背压与丢弃策略不做（Qt 网络无 pushback，丢弃会造成文本缺失）。
- A7：工具调用同样终态唯一：每个 `toolCallStarted` 必配一个 `toolCallFinished`；取消计为 `toolCallFinished` 且 `error.code == ToolCancelled`（与 04 §2.2、03 §7.4 一致）。
- A8：`started()` 必须经事件队列投递（`invokeMethod`/`singleShot(0)`），不得在 `send()` 栈内同步发射；保证 `QSignalSpy` 与"send 后 connect"都能收到（R-6）。
- A9：`failed(Error)` 不携带正文；部分结果由已发射的 `delta` 累加得到（R-5），`StreamInterrupted` 的 message 提示以 delta 为准。

---

## 8. 取舍、风险、被否决方案与非目标

### 8.1 关键取舍

| 取舍点 | 选择 | 放弃的 | 理由 |
| --- | --- | --- | --- |
| 构建系统 | CMake 为主，qmake 不承诺 | qmake 双维护 | 双构建系统成本高、易漂移；qmake 用户可自行加 `.pri` |
| 库形态 | 单目标 `Axon`，内部按目录分层 + 守卫脚本 | 拆 `AxonCore`/`AxonAdapters` 多目标 | 少目标少配置，分层用可执行检查守住；真需要再拆（见 8.5） |
| 公开面 | 13 个头、3 个 QObject 类 + 2 组端口 + 值类型 | 暴露 `IHttpTransport`、日志器、线程池 | 公开面越小，ABI 与文档负担越轻 |
| 可插拔 | 只公开 `LlmProvider` | 公开 `IHttpTransport`/工厂/插件 | YAGNI；QtNetwork 已够用，测试可包含私有头 |
| 错误 | 值对象 `Error` 返回/信号 | 异常、错误码全局表、`std::error_code` | 跨 DLL 边界异常危险；Qt 生态习惯信号 + 值 |
| 配置 | 值对象注入，example 读文件 | QSettings、全局单例、库内读文件 | 可测、可多实例、无隐藏状态 |
| 线程 | 库内自管线程细节，公开面单线程 | 要求使用方给线程池/事件循环 | 低侵入；使用方零线程心智负担 |
| 同步 API | 不提供 | `sendSync`/`waitForFinished` | 阻塞 UI 的 API 不该进库；Example 演示局部 `QEventLoop` |
| 静态/动态 | 默认静态 | 默认动态 | 低侵入：无 DLL 分发；需要共享时开关打开 |

### 8.2 风险登记

| 编号 | 风险 | 影响 | 缓解 | 触发信号 |
| --- | --- | --- | --- | --- |
| RK-1 | 无 Qt5 构建环境，阶段 2 骨架"看起来能编" | 高 | 阶段 2 先补环境或 CI；无环境时验收标注"未验证"，不冒充通过 | 阶段 2 无法产出构建日志 |
| RK-2 | Qt5.12 SSE 增量读取的粘包/半包处理 | 中 | 02 分册给分片解析算法 + 阶段 3 用固定分片用例回放 | 中文/emoji 出现乱码或截断 |
| RK-3 | 静态库依赖传播（`Qt5::Network`）漏配 | 中 | 4.8 表格 + 消费者样例工程验收 | 使用方链接失败 |
| RK-4 | 线程亲和误用（跨线程调 API） | 中 | Debug 断言 + 文档 + `invokeMethod` 范例 | 随机崩溃/信号丢失 |
| RK-5 | `Config` 值类型布局变化破坏 ABI | 低 | 明确不承诺值类型 ABI；主推源码集成 | 动态库升级后使用方崩溃 |
| RK-6 | 高 token 速率下信号风暴拖慢 UI | 中 | A6 预留节流扩展点；实测后按需加 | 流式时界面卡顿 |
| RK-7 | 工具安全边界（Shell 注入、路径穿越） | 高 | 默认关闭 + `ToolPolicy` + 03 分册的 jail 与白名单 | 评审发现越权用例 |
| RK-8 | DeepSeek/OpenAI 接口漂移（字段增删） | 中 | 解析宽容（忽略未知字段）+ 协议错误码细分 + 映射表集中 | 线上出现 `ParseError` |
| RK-9 | 模型返回未注册工具名或非法参数 | 中 | 回填错误消息，不崩溃；`ToolNotFound`/`ToolPolicyDenied` | 工具循环中断 |
| RK-10 | 密钥经日志/异常泄漏 | 高 | 值对象不落盘；`toJson` 打码；日志白名单字段 | 评审发现密钥出现在日志样例 |

### 8.3 被否决方案

| 方案 | 否决理由 | 何时重提 |
| --- | --- | --- |
| 全局单例 `Axon::instance()` | 多实例、测试隔离、DLL 卸载顺序全是坑 | 不重提 |
| 库内读配置文件（QSettings/INI） | 破坏"配置由 example 维护"；库失去无副作用属性 | 不重提 |
| 异常穿透公共 API | 跨 DLL 边界不安全；Qt 生态不惯用 | 不重提 |
| 暴露 `QNetworkReply` 或 `IHttpTransport` 公开接口 | 扩大 ABI、泄漏 HTTP 语义 | 若第三方确需替换传输（如自研 QUIC），再评估内部扩展 |
| 阻塞式 `sendSync` | 阻塞 UI；调用方易在主线程误用 | 若 CLI 场景明确需要，加独立头 `Axon/Sync.h` 并标注不推荐 |
| 多目标拆分 `AxonCore`/`AxonAdapters` | 阶段 1 收益低于配置成本 | 构建时间或依赖泄漏成为实际问题时 |
| qmake 支持 | 双构建系统维护成本 | 有明确 qmake 使用方时，提供 `.pri` 片段 |
| 插件式后端（`QPluginLoader`） | 无需求；动态库已能换 provider | 需要运行时热插拔后端时 |
| 默认开启的自动重试 | 重试与业务语义强相关；有增量重试会重复内容 | 若实测限流频繁，以 `Config` 开关（默认关闭）加入；见附录 B.2 X2 |
| 更复杂的流式背压/丢弃策略 | 16 ms + 8 KiB 合并已足够；丢弃会造成文本缺失，语义更糟 | 实测事件队列持续积压且合并不足时 |
| Qt6 支持 | 阶段 1 目标为 Qt5 存量软件 | Qt5 线稳定后单独评估 |
| 提供 UI 控件（聊天窗口） | 库定位是"前端无关" | 不重提；由 Example 或独立项目提供 |

### 8.4 非目标（YAGNI）

- 不做模型训练/微调/嵌入向量检索（RAG）——超出"接入"范畴。
- 不做多轮对话的持久化（存盘/数据库）——使用方可自行序列化 `Session::messages()`。
- 不做 UI、不做 Markdown 渲染、不做语法高亮。
- 不做 token 精确计数（不同模型分词器不同）——用 `context.compressThresholdTokens` 的估算阈值近似（03 §6.2）。
- 不做代理自动发现、不做证书管理界面。
- 不做工具沙箱（容器/VM 级隔离）——只做路径 jail 与命令白名单级别的策略（03 分册）。
- 不做协议自动协商、不做后端负载均衡/故障转移。
- 不承诺跨主版本二进制兼容、不承诺 Qt6、不承诺 qmake。

### 8.5 重议触发条件（什么情况下推翻上面的取舍）

| 决策 | 触发条件 | 重议方向 |
| --- | --- | --- |
| 单目标 `Axon` | 核心域误引 QtNetwork 反复出现，或构建时间超过可接受阈值 | 拆 `AxonCore`/`AxonAdapters`，用链接关系强制分层 |
| `IHttpTransport` 内部化 | 出现第三方传输实现需求（非 HTTP 协议、企业自研网关） | 提升为公开端口，补 ABI 承诺 |
| 不提供同步 API | CLI/脚本场景成为主要使用方 | 新增 `Axon/Sync.h`，隔离在独立头 |
| 值类型不做 pimpl | 动态库模式成为主交付方式且跨版本升级频繁 | 给 `Config`/`Response` 加 pimpl 或 accessor 化 |
| 流式合并参数开放给配置 | 实测需要更低延迟或更高吞吐 | 04 §4.3 把 16 ms/8 KiB 提为可配置项（当前硬编码） |

---

## 9. 阶段 2 验收标准草案

阶段 2 = **接口骨架**（头文件 + pimpl 桩 + CMake + 守卫），不含功能实现。逐条可判定：

| 编号 | 验收项 | 判定方式 | 通过标准 |
| --- | --- | --- | --- |
| A1 | 公开头仅 QtCore | 守卫脚本扫描 `include/Axon/**` | 出现 `QtNetwork`/`QtGui`/`QtWidgets` 即失败 |
| A2 | 公开头自洽 | 每个头单独编译为一个 TU | 全部通过，无隐式依赖 |
| A3 | 公共 API 完整 | 对照 3.1 类型总表逐项核对 | 13 个公开头齐备（3 个 QObject 类 + 2 组端口 + 值类型），Doxygen 注释齐全 |
| A4 | 无异常穿透 | 检查公共函数签名与 `.cpp` 边界 | 公共 API 无 `throw`；边界 `catch(...)` 桩就位 |
| A5 | 错误模型闭合 | 对照 3.4 枚举与 02 §7.1 / 03 §3.3 映射表 | 两册用到的每个错误码都在 01 的枚举中，无 `Unknown` 兜底滥用 |
| A6 | 配置契约 | 单元级核对（阶段 3 实现测试） | `fromJson`/`validate`/`deepSeekDefaults` 签名与默认值齐全 |
| A7 | 终态唯一 | 状态机声明与桩实现检查 | `Request::State` 与三终态信号齐备，重复终态被丢弃的路径存在 |
| A8 | 构建与导出 | `cmake -S lib -B build` + 构建 | 有 Qt5.12.6 环境时全绿；无环境则显式标注"环境待补"，不得记为通过 |
| A9 | 集成可用 | 消费者样例工程（`add_subdirectory` 与 `find_package` 各一） | 配置阶段成功，`Axon::Axon` 可链接 |
| A10 | 静态库依赖传播 | 消费者样例链接 | 不需手动加 `Qt5::Network` 也能链接成功 |
| A11 | 文档同步 | 核对 README/AGENTS.md/docs | 构建命令、集成步骤、高风险区与本文一致 |
| A12 | 示例骨架 | `lib/Example/CMakeLists.txt` 可配置 | 四个示例目录存在，Harness 可离线（FakeBackend）占位 |

阶段 3（Tests）与阶段 4（实现）的验收在各自阶段规划时细化；本文只锁定"阶段 2 骨架必须让后续阶段可直接开工"。

---

## 10. 关键决策清单（ADR 摘要）

| 编号 | 决策 | 一句话理由 |
| --- | --- | --- |
| D1 | 四层六边形：核心域 / 端口 / 适配器 / 组合根 | 让"换后端"与"加工具"都不触碰核心域 |
| D2 | 公开可插拔点只有 `LlmProvider`；`IHttpTransport` 为内部端口 | 公开面越小，ABI 与文档成本越低；测试可含私有头 |
| D3 | 组合根唯一在 `src/composition/DefaultComposition.cpp` | 具体依赖只在一处出现，便于审计 |
| D4 | 单目标 `Axon` + 目录分层 + CTest 守卫 | 少配置多检查；需要时再拆目标 |
| D5 | 配置为值对象 `Config`，example 读文件，库零 I/O、无单例 | 可测、可多实例、无隐藏状态 |
| D6 | 错误统一为 `Error{code,message,detail,fieldPath,httpStatus,retryAfterMs,retryable}`，异常不穿透；`ErrorCode` 由 01 统一分配 | 跨 DLL 安全、Qt 生态惯用；两处分册只补枚举项，不各自造错误类型 |
| D7 | `Client`/`Session`/`Request` 为 QObject + pimpl，信号为唯一异步出口 | 低侵入（Qt 使用方零学习成本）+ ABI 隔离 |
| D8 | 异步 API 对所有使用方呈现单线程视图，线程模型封装在库内 | 使用方不碰线程；线程模型集中在 04 一处分册 |
| D9 | 终态唯一 + 终态后 `deleteLater` | 消除"悬空 Request"与重复信号两类常见 bug |
| D10 | 公开头仅 QtCore，QtNetwork/QProcess 只在 `.cpp` | 存量工程接入不被迫链接网络模块（静态库场景） |
| D11 | 默认静态库，动态库为可选 | 低侵入优先；动态库补导出宏与 ABI 承诺 |
| D12 | 不提供同步 API、不做 Qt6、不做 qmake | YAGNI，减少维护面；有明确需求再按 8.5 重议 |
| D13 | 工具默认全关，显式启用；策略集中在 `ToolPolicy` | 最小权限，安全边界单一实现 |
| D14 | 值类型不承诺跨版本 ABI | 避免为 ABI 把 `Config` 做成 accessor 迷宫 |
| D15 | `Config` 字段全集由 03 拥有；01 只规定"值对象 + example 读文件 + 库零 I/O"的承载方式 | 一处定义字段，避免两册各写一份默认值 |
| D16 | 工具端口为**同步** `execute`，异步性由执行器提供 | 工具作者不写状态机；超时/取消/并发只在执行器实现一次 |

---

## 附录 A：术语表

| 术语 | 英文 | 含义 |
| --- | --- | --- |
| 六边形架构 | Hexagonal Architecture | 把业务核心与外部技术隔离的架构风格，端口与适配器是它的两个核心概念 |
| 核心域 | Core Domain | 不含 I/O 的业务编排与状态层 |
| 端口 | Port | 核心域定义的抽象接口，代表"需要外部世界提供的能力" |
| 适配器 | Adapter | 端口的具体实现，承载网络/文件/进程等技术细节 |
| 组合根 | Composition Root | 唯一构造具体实现并完成依赖注入的位置 |
| 值对象 | Value Object | 无身份、按值比较与传递的数据结构（`Config`、`Error`、`ChatMessage`、`Response`） |
| 依赖倒置 | Dependency Inversion | 高层与低层都依赖抽象，抽象不依赖细节 |
| 低侵入 | Low-intrusion | 接入方只需极少改动即可使用库 |
| pimpl | Pointer to Implementation | 编译防火墙惯用法，私有数据只存在于实现文件 |
| ABI | Application Binary Interface | 二进制接口，决定已编译产物能否与新版本库混用 |
| SSE | Server-Sent Events | 服务器推送事件，OpenAI 兼容接口的流式响应格式 |
| 最小权限 | Least Privilege | 默认关闭高风险能力，按需显式开启 |
| 终态 | Terminal State | 一次请求的最终状态：完成/失败/取消，三选一且只发生一次 |

## 附录 B：分册职责边界

| 分册 | 负责 | 不负责 |
| --- | --- | --- |
| 01（本文） | 分层与依赖规则、公共 API 形态、错误模型与枚举、集成方式、头文件与 ABI 约束、目录与验收 | 协议字段细节、工具安全策略细节、线程实现细节 |
| 02 协议与多后端适配 | `LlmProvider`/`IHttpTransport` 精确签名、OpenAI/DeepSeek 字段、SSE 分片解析、错误码映射表 | 公共 API 形态、配置归属、线程模型 |
| 03 工具系统与配置 | `Tool` 精确签名、工具清单与默认开关、JSON Schema、安全边界、`Config` 字段全集 | 协议解析、CMake/集成方式 |
| 04 Qt 异步与线程 | 信号集与线程模型、事件循环、超时器实现、Qt5.12/C++11 限制、QtTest 异步验证 | 公共 API 命名（以 01 为准）、协议与工具语义 |

冲突处理：命名与边界以 01 为准；签名细节以 02/03 为准；线程实现以 04 为准；冲突提交评审裁决。

### B.1 跨分册对齐状态（截至本稿）

| 项 | 结论 | 依据 |
| --- | --- | --- |
| 公共 API 命名 | 以 01 为准（`Client`/`Session`/`Request` + 3.1 类型表） | 01 §3.1 |
| 错误模型 | `Error` 结构与 `ErrorCode` 枚举由 01 统一；02/03 只补枚举项 | 01 §3.4、02 §2.1、03 §3.3 |
| 取消语义 | 独立终态 `cancelled()` / `onCancelled()`，不占用 `ErrorCode` | 01 §3.5、02 §2.1 |
| 协议端口签名 | 以 02 为准（`sendChat`/`cancel`/`ILlmSink`） | 02 §2.1 |
| 工具端口签名 | 以 03 为准（同步 `execute` + `ToolContext` 协作取消） | 03 §3.1 |
| 配置字段与默认值 | 以 03 §6.2 为准；01 只定承载方式 | 03 §6.1/§6.2 |
| 传输端口 | 内部 `IHttpTransport`，目录 `src/adapter/net/` | 01 §2.3、02 §8.2 |
| 线程模型 | 不设网络 worker 线程（QNAM 在 Client 线程事件驱动）；库内唯一自管线程是每 Client 一个工具线程池 | 04 裁决、02 §2.3、03 §7.1 |
| 超时职责 | 连接/空闲超时归适配器；总时长归核心域 `Request`（默认关闭，覆盖工具循环） | 04 裁决、01 §3.5 |
| 工具事件 | `toolCallStarted(callId,toolName)` / `toolCallFinished(callId,result,error)` / `toolApprovalRequested(info)` 挂在 `Request`；确认应答走 `ToolApprovalHandler` + `ToolApprovalReply` | 01 §7.3、04 §2.2、03 §7.4 |
| 工具定义结构 | `ToolSpec` 唯一定义在 `Types.h`（`parameters` 为 JSON Schema 对象，字段名由 `parametersSchema` 改来）；端口方法 `Tool::parametersSchema()` **保留**（R-1） | 01 §3.1、02 §2.1、03 §3.4 |
| 线程与信号实现 | 以 04 为准；01 只定"事件在 Client 线程到达" | 04 |

### B.2 待裁决冲突（提交评审与汇总阶段裁决）

| 编号 | 原冲突 | 裁决结果 | 状态 |
| --- | --- | --- | --- |
| X1 | 超时默认值与语义：02 §7.3 连接 10 s / 空闲 120 s / 无总时长；03 §6.2 `requestTimeoutMs=60000` / `streamIdleTimeoutMs=30000` | **采纳 02 的在线经验**：空闲 120 s（思考模式首 token 可等数分钟；第三方网关多不发 keep-alive）；连接 10 s；总时长默认关闭（`requestTimeoutMs` 改用 `0`）。最终字段名以 03 §6.2 为准：`connectTimeoutMs` / `streamIdleTimeoutMs` / `requestTimeoutMs` | **已解决**（02 §7.3、03 §6.2 已同步） |
| X2 | 重试默认值：02 §7.4 默认 0 次；03 §6.2 `maxRetries` 默认 2 | 采纳 02：库默认 0 次、不内置自动重试；是否重试由使用方决定，且"已有增量绝不重试"为硬规则。03 的 2 仅作 example 示例值 | **已解决**（03 已改为 0） |
| X3 | `Error` 字段命名：03 §3.3 原用 `path` | 统一为 `fieldPath`（`path` 与文件系统路径混淆）；工具错误不填 `fieldPath`，文件路径进 `message` | **已解决**（03 §3.3 已改名） |
| X4 | 工具事件名与载荷：03 §7.4 明确"以 01/04 定稿为准" | 见 01 §7.3：`toolCallStarted(callId,toolName)` / `toolCallFinished(callId,result,error)` / `toolApprovalRequested(info)`，均挂 `Request`；确认应答走 `ToolApprovalHandler`（应答接口 `ToolApprovalReply`） | **已解决**（签名采 04 §2.2） |
