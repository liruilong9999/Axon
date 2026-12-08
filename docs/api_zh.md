# Axon API 索引（api_zh.md）

> **状态（阶段 2 骨架）**：本文件是 13 个公开头文件的**索引**，不是契约本体。
> 唯一契约是 `lib/Axon/include/Axon/*.h` 本身；本文件只回答"想知道某个能力该看哪个头、
> 哪一节设计"。当前仓库**无编译环境**，头文件均**未编译验证**；功能实现从阶段 4 开始，
> 阶段 2/3 只有声明与桩。

## 1. 头文件总览（13 个）

| 头文件 | 主要类型 | 一句话职责 | 设计章节 |
| --- | --- | --- | --- |
| [`Axon/Export.h`](../lib/Axon/include/Axon/Export.h) | `AXON_EXPORT` | 公开符号导出宏：默认静态库展开为空，动态库模式按"构建中/使用方"分派导出与导入 | 主文档 §3.1、01 §5.4 |
| [`Axon/Version.h`](../lib/Axon/include/Axon/Version.h) | `AXON_VERSION*`、`axon::version()` | 编译期版本宏与运行期版本查询，用于诊断与头/库版本一致性检查 | 主文档 §3.1、01 §5.4 |
| [`Axon/Types.h`](../lib/Axon/include/Axon/Types.h) | `MessageRole`、`ToolCall`、`ToolSpec`、`ChatMessage`、`ChatRequest`、`FinishReason`、`TokenUsage`、`Response` | 协议值类型：消息模型、工具定义、一次聊天请求与回合结果；纯值、可跨线程 | 主文档 §3.2、02 §3.1 |
| [`Axon/Error.h`](../lib/Axon/include/Axon/Error.h) | `ErrorCode`、`Error` | 统一错误模型：唯一错误载体（不抛异常、不用字符串错误码） | 主文档 §3.3、01 §3.4、02 §7.1、03 §3.3 |
| [`Axon/ProviderConfig.h`](../lib/Axon/include/Axon/ProviderConfig.h) | `ProviderConfig` | 后端与网络参数值对象（类型/地址/模型/超时/重试/扩展头与体），密钥私有持有 | 主文档 §6.2、02 §4.1、03 §6.2/§6.5 |
| [`Axon/Config.h`](../lib/Axon/include/Axon/Config.h) | `Config`、`ContextConfig`、`ToolsConfig`、`LoggingConfig`、`LogLevel` | 全部配置的值对象：JSON 纯转换、默认预设、校验、诊断输出 | 主文档 §6.2、01 §3.3、03 §6 |
| [`Axon/ToolPolicy.h`](../lib/Axon/include/Axon/ToolPolicy.h) | `ToolPolicy`、`DangerousCommandPolicy` | 工具安全策略值对象：危险命令档位、确认开关、工具轮数上限、白名单 | 主文档 §3.4/§5、03 §5.5.1 |
| [`Axon/Tool.h`](../lib/Axon/include/Axon/Tool.h) | `Tool`、`ToolContext`、`ToolResult`、`ToolCallInfo`、`ToolApprovalHandler`、`ToolApprovalReply` | 工具端口与宿主确认通道：宿主实现 `Tool` 即可被模型调用 | 主文档 §3.4、03 §3/§5.5.2 |
| [`Axon/LlmProvider.h`](../lib/Axon/include/Axon/LlmProvider.h) | `LlmProvider`、`ILlmSink` | 协议端口：替换后端 = 实现本端口并在组合根注入，不改核心域 | 主文档 §3.4、02 §2/§6 |
| [`Axon/Client.h`](../lib/Axon/include/Axon/Client.h) | `Client` | 门面与组合根：配置注入、会话创建、工具管理、密钥覆盖、全局错误出口 | 主文档 §3.5/§3.7、01 §3.2、04 §1/§2 |
| [`Axon/Session.h`](../lib/Axon/include/Axon/Session.h) | `Session` | 会话：消息历史、系统提示词、发送入口与批量取消 | 主文档 §3.5、04 §2 |
| [`Axon/Request.h`](../lib/Axon/include/Axon/Request.h) | `Request`、`RequestOptions`、`Request::State` | 一次请求回合的异步事件源：状态机、8 个信号、终态后自动释放 | 主文档 §3.5/§7、04 §2.2/§2.4 |
| [`Axon/Axon.h`](../lib/Axon/include/Axon/Axon.h) | —（聚合头） | 一次引入其余 12 个公开头；对编译时间敏感时按需 include 具体头 | 主文档 §3.1 |

## 2. 按任务找入口

| 想做的事 | 从头文件开始 | 说明 |
| --- | --- | --- |
| 接入一个存量 C++/Qt 软件 | `Client.h` → `Session.h` → `Request.h` | 注入配置 → 建会话 → 发送并连信号；最小接入步骤见主文档 §9.3、01 §4.7 |
| 读/写配置、给默认值 | `Config.h`、`ProviderConfig.h` | 库只做 JSON→值对象的纯转换；文件与环境变量归 example（03 §6.1） |
| 处理失败 | `Error.h` | 以 `ErrorCode` 分支、`message` 展示、`detail` 只进日志；映射表见 02 §7.1、03 §3.3 |
| 让模型调用宿主功能 | `Tool.h`、`ToolPolicy.h` | 注册 `Tool` → 显式启用 → 危险操作走 `ToolApprovalHandler`（默认全关、fail-closed） |
| 换后端 / 接自建网关 | `LlmProvider.h`、`ProviderConfig.h` | 设置 `baseUrl` + `extraBody`，或实现 `LlmProvider` 注入 |
| 自己造消息与结果对象 | `Types.h` | 纯值类型；`Response` 出现在 `Request::finished` 信号里 |
| 查询版本、写导出宏 | `Version.h`、`Export.h` | 动态库/静态库差异只在 `Export.h` |

## 3. 跨头约定（索引，不重复正文）

- **线程**：公开对象都属于 `Client` 所属线程（该线程必须有事件循环）；跨线程只传值，
  回投用队列调用；`started` 经事件队列投递、不在发送栈内发射（04 §2.5、主文档 §8.2）。
- **值类型与元类型**：`Error`、`Response` 等出现在信号参数里的值类型已在各自头声明元类型，
  库在 `Client::create` 内统一注册（04 §1.6）。
- **错误**：公共 API 不抛异常，错误只经 `axon::Error` 表达；取消走独立终态，不算错误。
- **配置**：库内无全局配置、无单例、不读文件/环境变量；配置由 example 维护后经
  `Client::create` 一次性注入（03 §6.1、AGENTS.md §9）。
- **公开头边界**：全部 13 个头只依赖 QtCore 且自包含；违规由 `AxonGuards`（静态扫描）
  与 `AxonHeaderHygiene`（逐头单独编译）阻断（主文档 §10.3、01 §5.5）。

## 4. 维护规则

1. 本文件只做索引与入口导航，**不复制签名**；签名与注释以头文件为准。
2. 新增/删除公开头时同步本表，并回到主文档 §3.1 与 §11.1 更新清单。
3. 阶段 3 起，本文件可补"每个公开头对应的测试文件"一列；阶段 5 可补示例入口。
