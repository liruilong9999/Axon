# Axon 设计分册 03：核心工具、启用禁用、配置与安全

> 分册编号：03  
> 阶段：阶段 1（设计文档，不含实现）  
> 状态：已评审（阶段 1）  
> 作者：tools（工具系统与配置设计）  
> 依赖分册：01 架构与公共 API、02 协议适配、04 Qt 异步与线程  
> 命名对齐：命名空间 `axon`、端口 `Tool`、注册表 `ToolRegistry`、安全策略值对象 `ToolPolicy`、错误 `Error/ErrorCode` 均由 01 分册确定。本文已按主文档 §12.4 的裁决 R-1～R-14 与 t6 复评意见回写（阶段 1 返工）；与 01/02/04 或主文档冲突时，以主文档 §12.4 的裁决口径为准。

---

## 0. 摘要与关键决策

本分册定义三件事：**模型能用哪些工具**、**这些工具怎么被安全地执行**、**宿主怎么用配置和代码控制它们**。设计取向是"最小集 + 默认关闭 + 失败即关闭（fail-closed）"，宁少勿多。

| 编号 | 决策 | 一句话理由 |
| --- | --- | --- |
| D1 | 内置工具只做 4 个：`os_info`、`file_read`、`file_write`、`shell_exec` | 覆盖用户明确要求的能力；列目录/环境变量/进程等一律不做，见 2.2 |
| D2 | 内置工具**默认全部关闭**，需宿主显式开启 | 与 01 一致：接入方必须自己表态要开放什么能力 |
| D3 | `Tool::execute()` 是**同步**接口，由库的线程池调度到工具线程执行，完成回调回到 Client 线程 | 工具作者写起来最简单，超时/取消/并发集中在一处，假工具易测（见 3.1 偏差说明） |
| D4 | 工具注册表暴露**中立的** `ToolSpec`，不暴露 OpenAI 线格式 | 协议映射归 02 分册，工具层不感知厂商字段 |
| D5 | 被禁用的工具**不出现在**请求的 `tools` 字段里；执行前仍二次校验 | 不诱导模型调用 + 不信任模型（纵深防御） |
| D6 | 路径安全靠"工作目录围栏（workspace jail）+ 规范化后前缀校验"，不做操作系统沙箱 | 跨平台成本与兼容性不允许；边界见 9.1 |
| D7 | `shell_exec` 子进程环境变量**默认不继承**，改白名单 | 否则模型一句 `echo %DEEPSEEK_API_KEY%` 就能拿到密钥 |
| D8 | 危险命令判定是**值对象 `ToolPolicy`** 上的声明式规则；需要交互时走 `Client` 的**异步确认应答对象 `ToolApprovalReply`**（公开头无 `std::function`） | 库无 UI，不能阻塞事件循环做弹窗确认（R4/C-5） |
| D9 | 配置是**值对象**，由 example 读文件/读环境变量后传入；库不读文件、不扫目录、不读注册表、不读环境变量 | 满足"低侵入、低耦合"，且库可完全离线测试 |
| D10 | 配置解析提供纯函数 `Config::fromJson()` + `validate()`；未知字段忽略并记警告，类型/范围错误直接失败 | 向前兼容与"别静默出错"的折中 |
| D11 | 所有工具执行走同一个 `QThreadPool`，完成事件经队列连接回到 Client 线程 | 事件循环永不被阻塞；详见 04 分册 |
| D12 | 日志只记工具名、调用 ID、耗时、错误码、字节数；**不记参数原文、不记绝对路径、不记密钥** | 参数里可能就有密钥 |
| D13 | 工具是**纯执行器**，不发起下一轮请求；工具循环由核心域驱动，上限 `maxToolRounds` 默认 5 | 与 01 一致；工具不应感知对话状态 |

---

## 1. 设计目标、非目标与分册边界

### 1.1 目标

1. 提供一组开箱可用、**默认安全**的内置工具，宿主改几行配置就能用。
2. 工具系统与模型协议解耦：新增工具不改协议代码，新增后端不改工具代码。
3. 工具可启用/禁用，且禁用是**真的拒绝执行**，不只是"不告诉模型"。
4. 所有工具执行异步，宿主事件循环（event loop）不被阻塞。
5. 配置完全由宿主（example）持有，库侧只接收值对象，无隐藏 I/O。

### 1.2 非目标

- 不做恶意代码隔离（不是杀毒、不是容器、不是权限系统）。
- 不做工具市场、不做工具热更新、不做工具权限分级模型（RBAC）。
- 不做配置文件自动发现（不读 `QStandardPaths`、不读 `QSettings`、不读注册表）。
- 不做工具输出的增量流式回填（模型侧 `tool` 消息本来就是一次性文本）。

### 1.3 与其它分册的边界

| 主题 | 归属 | 本分册提供什么 |
| --- | --- | --- |
| 客户端类、会话生命周期、公共 API 外形 | 01 | 工具相关方法/信号的语义契约 |
| 工具调用回路（assistant → tool_calls → tool 消息 → 下一轮）的编排 | 01 | 单次调用的执行契约、结果格式、错误码、`maxToolRounds` |
| `tools` / `tool_calls` 的线格式（wire format）映射 | 02 | 中立 `ToolSpec` 结构；映射表见 3.5 |
| 线程、线程池、事件投递机制、取消传播实现 | 04 | 工具侧线程需求与完成/取消事件清单（7 节） |
| `Tool`/`ToolRegistry`/`ToolPolicy` 的字段与安全语义 | **03（本文）** | 精确签名、Schema 子集、围栏算法、规则表 |
| `Config` 值对象字段、校验、默认值 | **03（本文）** | 完整字段表（6 节） |

---

## 2. 内置工具清单与取舍

### 2.1 MVP 内置工具（4 个）

工具名遵循 OpenAI 兼容接口的命名约束（`[a-zA-Z0-9_-]`），统一用小写下划线（snake_case）。

| 工具名 | 用途 | 默认 | 风险 | 关键参数 | 返回 |
| --- | --- | --- | --- | --- | --- |
| `os_info` | 告诉模型宿主是什么操作系统、什么架构、什么版本 | **关闭** | 低 | 无（Schema 为 `{"type":"object","properties":{}}`，不可省略） | 结构化文本（操作系统名/版本/架构/路径分隔符/临时目录） |
| `file_read` | 读取工作目录围栏内的文本文件 | **关闭** | 低-中（信息泄露） | `path`（必填）、`maxBytes`（可选，受上限约束） | UTF-8 文本；超限时截断并带明确标记 |
| `file_write` | 在围栏内写入 UTF-8 文本文件 | **关闭** | 高（不可逆） | `path`（必填）、`content`（必填） | 写入字节数、是否新建/覆盖 |
| `shell_exec` | 在围栏内执行一条 shell 命令 | **关闭** | 极高 | `command`（必填）、`cwd`（可选，围栏内） | 退出码、stdout、stderr（均有上限） |

默认值取"全关"，与 01 分册一致：接入方必须显式表态。开启成本极低（配置里一个 `"enabled": true`），而"默认开"意味着每个接入方都在不知情的情况下把机器交给了模型。

内置工具的实现位置（与 01 对齐）：**私有头文件 + 私有实现**，不进 `include/Axon/`：

```text
lib/Axon/
├─ include/Axon/           对外公开头文件（仅 QtCore）
└─ src/
   ├─ core/                客户端、编排、注册表
   ├─ internal/            内部领域设施（纯 QtCore、无 I/O；核心域可直用，满足主文档 §2.3 R4）
   │  ├─ ShellCommandGuard.h/.cpp  危险命令规则（见 5.5.3）
   │  └─ ToolPolicyImpl.h/.cpp     安全策略判定（见 5.5.1、4.4）
   └─ adapter/tools/       内置工具（私有头，不导出）
      ├─ OsInfoTool.h/.cpp
      ├─ FileReadTool.h/.cpp
      ├─ FileWriteTool.h/.cpp
      ├─ ShellExecTool.h/.cpp
      ├─ PathGuard.h/.cpp        路径围栏
      └─ ToolPolicyImpl.h        转发头（实现在 internal；仅兼容阶段 3 测试契约路径）
```

归属说明（R4）：`ShellCommandGuard` / `ToolPolicyImpl` 是**纯 QtCore 领域策略、无 I/O**，放在 `src/internal/`，核心域（`src/core/ToolExecutor.cpp`）可直接包含；`src/adapter/tools/ToolPolicyImpl.h` 只是转发头，用于维持阶段 3 测试的 include 路径（测试不可改）。

参数 Schema 一律是 JSON Schema（JSON 模式）的**子集**（Qt 5 无内置校验器，校验器自研，见 3.2）：

```json
{
  "type": "object",
  "properties": {
    "path": { "type": "string", "description": "相对工作目录的文件路径，禁止越界" }
  },
  "required": ["path"],
  "additionalProperties": false
}
```

### 2.2 逐项取舍（YAGNI 优先）

| 候选工具 | 结论 | 理由 | 什么时候再加 |
| --- | --- | --- | --- |
| 列目录 `list_dir` | **不做** | 模型在宿主软件里通常拿到的是宿主给的具体路径，不需要自主探索；若 shell 开启，`dir`/`ls` 已覆盖；为它多一个工具、多一份越权面，不划算 | 当出现"模型必须自主发现文件"的真实需求时再加，独立工具，端口不变 |
| 读环境变量 `env_get` | **不做** | 直接泄露密钥/凭据，与 D7、5.7 冲突；`os_info` 已提供必要白名单字段 | 不做。宿主确有需要时注册自定义 `Tool`，并在自己的策略里把关 |
| 进程列表/结束进程 `process_*` | **不做** | 平台差异大（`tasklist`/`ps` 输出解析）、破坏性高、与 `shell_exec` 能力重叠 | 不做。宿主可自定义工具 |
| HTTP 请求 `http_get` | **不做** | 与 `shell_exec` 重叠，且引入新的外发通道；外发控制属于宿主职责 | 不做 |
| 剪贴板 / 截图 / 数据库 | **不做** | 全部是宿主业务域，应由宿主以自定义 `Tool` 注册，库不该内置 | 不做（这正是 `Tool` 端口存在的意义） |
| 文件编辑 `file_edit`（按行替换） | **不做** | 差分编辑是"编程助手"的需求，不是"存量软件接入 AI"的需求；`file_read` + `file_write` 够用 | 若真有代码生成场景，先加 `file_edit` 再加 `list_dir` |
| 磁盘/存储信息 `disk_info` | **不做** | `os_info` 的边缘字段，无明确用途 | 不做 |

结论：**4 个**。工具数量本身也是攻击面，每多一个工具就多一份提示词长度、一份越权路径、一份测试矩阵。

### 2.3 启用前提（总表）

| 工具 | 默认 enabled | 生效前提（全部满足才可用） |
| --- | --- | --- |
| `os_info` | false | 配置 `tools.osInfo.enabled=true` |
| `file_read` | false | 开启 + `tools.workspaceRoot` 已配置且存在 |
| `file_write` | false | 开启 + 围栏有效 + 策略放行 |
| `shell_exec` | false | 开启 + 围栏有效 + 策略放行（危险命令另需宿主确认） |

围栏（`workspaceRoot`）为空时，`file_*` 与 `shell_exec` 一律视为不可用，并在启动时打一条警告日志——**失败即关闭**（fail-closed），而不是退化为"允许任意路径"。

---

## 3. 工具抽象（Tool 端口）

### 3.1 端口接口

`Tool` 是六边形架构里的**被驱动端口（driven port）**：库定义、宿主或库内置实现。公开头文件只依赖 QtCore（`QString`/`QJsonObject`/`QJsonArray`/`QJsonValue`），不出现 QtNetwork、QProcess、Widgets。

```cpp
namespace axon {

class ToolContextPrivate;   ///< 私有实现（impl），定义在库内私有头，不进公开头

/// 工具执行结果（成功时才有意义）
struct ToolResult
{
    QString text;            ///< 给模型看的文本结果，回填为 tool 消息的 content
    QJsonObject meta;        ///< 元数据（耗时、字节数、是否截断），不发给模型
};

/// 工具执行上下文：协作式取消标志 + 只读配置快照（不可拷贝；析构在 .cpp 定义，MIN-05）
class ToolContext
{
public:
    ToolContext();
    ~ToolContext();                       ///< 析构在 .cpp（QScopedPointer 需要完整类型）
    Q_DISABLE_COPY(ToolContext)

    /// 查询是否已被请求取消；工具应在长循环中周期调用
    bool isCancellationRequested() const;
    /// 围栏根目录（绝对路径，已规范化）；未配置时为空
    QString workspaceRoot() const;
    /// 本次调用的唯一 ID，便于日志关联
    QString callId() const;
    /// 所属请求 ID
    QString requestId() const;

private:
    QScopedPointer<ToolContextPrivate> d_ptr;  ///< 实现细节不进公开头
};

/// 工具端口：宿主实现此接口即可让模型调用自己的功能
class Tool
{
public:
    virtual ~Tool() = default;

    /// 工具名：匹配 [A-Za-z0-9_-]{1,128}，全局唯一，不得使用保留前缀 axon.
    virtual QString name() const = 0;
    /// 给模型看的一句话说明（建议中文）
    virtual QString description() const = 0;
    /// 参数的 JSON Schema 子集（见 3.2）；无参工具也必须返回
    /// {"type":"object","properties":{}}，不得返回空对象
    virtual QJsonObject parametersSchema() const = 0;

    /// 执行工具；**在工具线程中调用**，允许阻塞，禁止操作 UI。
    /// @retval true  成功，result 已填充
    /// @retval false 失败，error 已填充（不得抛异常出界，见 3.1.4）
    virtual bool execute(const QJsonObject &arguments,
                         ToolContext &context,
                         ToolResult *result,
                         Error *error) = 0;
};

} // namespace axon
```

#### 3.1.1 为什么同步（已于 01 定稿）

01 曾在早期草案写"`execute`+回调"，现已定稿为**同步端口**（01 §10 工具端口签名、附录 B.1），与本册一致，无待决偏差。理由：

- 文件 IO 与 `QProcess` 都能在普通线程里同步完成（`QProcess::waitForFinished` 不要求事件循环）。
- 同步接口让"超时、取消、并发上限、日志、异常兜底"全部集中到执行器一处；工具作者不写状态机。
- 完成回调由库在 Client 线程发出（`toolCallFinished` / `Request` 的 8 信号，见 04 §2.2），工具不参与事件投递，也就不必管理回调生命周期与重入。
- 若做成异步端口（`execute(args, callback)`），每个工具都要自建状态机、自己处理"取消后回调还来不来"，测试成本翻倍，收益为零（R9）。

#### 3.1.2 为什么取消不是虚函数

取消是"查询标志 + 工具自己决定何时退出"的协作式模型：`shell_exec` 在等待循环里轮询标志并杀进程树；`file_read` 每读一块检查一次。给 `Tool` 加 `cancel()` 会引入跨线程调用工具对象的线程安全问题，收益为零。

#### 3.1.3 线程亲和与所有权

- `execute()` 只在库的工具线程被调用；**同一工具实例不并发执行**（同一工具名的调用串行化），工具内部无需加锁。
- `ToolRegistry` **不拥有** `Tool` 对象（与 01 一致），只存裸指针。因此有两条硬约束：
  - 工具对象必须在 `unregisterTool()` 之后才可销毁；
  - 销毁前必须确认没有在途调用（`isToolBusy(name)` 返回 false，或等 `toolCallFinished` 事件）。
- 库不会延长工具对象寿命：注销后不再分发新调用，但**不等待**在途调用结束。违反上述约束 = 悬空指针（debug 构建下有断言）。

#### 3.1.4 异常与失败

工具实现**不得让异常逃出 `execute()`**。执行器在边界做兜底 `try/catch`（编译开启异常时），把任何异常转成 `ErrorCode::ToolExecutionFailed`；不把异常跨线程传播（与 01 的"异常不穿透"一致）。失败一律走返回值 + `Error`，不走异常——这也是 cpp-qt-style 的"true=成功、false=失败"约定。

#### 3.1.5 命名与风格

遵循 cpp-qt-style：成员 `m_` 前缀、指针 `m_p` 前缀、函数小驼峰、类名大驼峰、`QString` 不用 `QStringLiteral`。公开值对象（`ToolPolicy`、`ToolSpec`、`ToolResult`）的数据成员例外，用无前缀 camelCase——它们是公开数据，不是内部状态。

### 3.2 参数校验（JSON Schema 子集）

Qt 5 没有 JSON Schema 实现，不引入第三方库（会破坏"公开头文件仅 QtCore + 最小依赖"）。自研一个**只做必要检查**的校验器，支持：

| 关键字 | 支持 | 说明 |
| --- | --- | --- |
| `type` | `object`/`string`/`number`/`integer`/`boolean`/`array` | 顶层必须是 `object` |
| `properties` | 是 | 递归一层即可（工具参数没有深层嵌套需求） |
| `required` | 是 | 缺失 → `ToolInvalidArguments` |
| `enum` | 是 | 字符串枚举 |
| `minimum`/`maximum` | 是 | 数值范围（含 `maxBytes`、`timeoutMs` 这类） |
| `maxLength` | 是 | 字符串长度（防超长 `content`） |
| `additionalProperties` | 宽松处理 | 未知字段**忽略并记 debug 日志**，不拒绝——模型偶尔会多塞字段，硬拒会让对话卡死 |
| `oneOf`/`anyOf`/`$ref`/`pattern` | **不支持** | 内置工具不用；自定义工具若用了，视为无约束（记警告） |

校验时机：**执行前、策略判定前**。参数不合法直接返回错误，不进工具线程，不触发策略钩子。

### 3.3 错误模型（Error / ErrorCode）

与 01 统一：所有失败返回 `axon::Error`，不返回字符串错误码。**`ErrorCode` 枚举由 01 §3.4 统一定义**（含 02 的网络类错误码），本文不重复定义枚举，只登记 03 贡献的枚举项与其稳定错误串；枚举数值不对外承诺，日志一律打名称。

```cpp
namespace axon {

/// 错误值对象（完整定义见 01 §3.4；此处仅列 03 用到的字段与取值约定）
struct Error
{
    ErrorCode code = ErrorCode::NoError; ///< 机器可读错误码，定义见 01 §3.4
    QString message;                     ///< 中文短句，可直接展示或写日志
    QString detail;                      ///< 诊断细节（底层 errno/系统提示），只进日志
    QString fieldPath;                   ///< 配置字段路径，如 tools.fileRead.maxBytes
    int httpStatus = 0;                  ///< HTTP 状态码；工具/配置错误恒为 0
    int retryAfterMs = 0;                ///< 建议重试等待；工具/配置错误恒为 0
    bool retryable = false;              ///< 是否可重试；工具/配置错误恒为 false

    bool isError() const;                ///< code != NoError
    QString toString() const;            ///< "code|message|fieldPath"，供日志
};

} // namespace axon
```

03 视角的字段约定：

| 字段 | 工具/配置错误怎么填 |
| --- | --- |
| `code` | 必填，取值见下方稳定错误串表 |
| `message` | 必填，面向人的中文短句（回填给模型的就是它） |
| `detail` | 可选，底层原因（`QFile::errorString()` 等），**只进日志，不回填模型** |
| `fieldPath` | 仅配置类错误填充（如 `tools.shell.timeoutMs`）；工具错误不填——文件路径放 `message`，避免与"字段路径"混淆 |
| `httpStatus` / `retryAfterMs` / `retryable` | 工具与配置错误恒为 `0/0/false`；由 02 的网络路径使用 |

03 贡献的枚举项（其余由 01/02 定义）：

`ConfigUnsupportedVersion`、`ConfigInvalidType`、`ConfigInvalidValue`、`ConfigInvalidRange`、`ConfigMissingKey`、`ConfigInvalidWorkspaceRoot`、`ConfigUnknownProvider`、`ConfigMissingApiKey`；`ToolNotFound`、`ToolDisabled`、`ToolInvalidArguments`、`ToolPolicyDenied`、`ToolConfirmationDenied`、`ToolConfirmationTimeout`、`ToolPathInvalid`、`ToolPathOutsideWorkspace`、`ToolFileNotFound`、`ToolFileExists`、`ToolFileTooLarge`、`ToolEncodingUnsupported`、`ToolIoError`、`ToolTimeout`、`ToolCancelled`、`ToolExecutionFailed`、`ToolAlreadyRegistered`、`ToolInvalidName`（`ToolLoopExceeded` 归核心域，见 3.6）。

约定：

1. **失败也是一条正常的 `tool` 消息**，让模型有机会自我纠正；只有"整轮请求被取消"不产生消息（整轮终止）。
2. 回填给模型的 `content` 固定前缀 `工具执行失败（<稳定错误串>）：<message>`，例如 `工具执行失败（tool.path_outside_workspace）：路径越出工作目录`。
3. **稳定错误串**由 `ErrorCode` 映射而来，入库日志与测试断言都依赖它，不允许随手改：

| ErrorCode | 稳定错误串 | 日志级别 |
| --- | --- | --- |
| `ToolNotFound` | `tool.not_found` | warning（提示词漂移信号） |
| `ToolDisabled` | `tool.disabled` | warning |
| `ToolInvalidArguments` | `tool.invalid_arguments` | info |
| `ToolPolicyDenied` | `tool.policy_denied` | warning |
| `ToolConfirmationDenied` | `tool.confirmation_denied` | info |
| `ToolConfirmationTimeout` | `tool.confirmation_timeout` | warning |
| `ToolPathInvalid` | `tool.path_invalid` | warning |
| `ToolPathOutsideWorkspace` | `tool.path_outside_workspace` | warning |
| `ToolFileNotFound` | `tool.file_not_found` | info |
| `ToolFileExists` | `tool.file_exists` | info |
| `ToolFileTooLarge` | `tool.file_too_large` | info |
| `ToolEncodingUnsupported` | `tool.encoding_unsupported` | info |
| `ToolIoError` | `tool.io_error` | warning |
| `ToolTimeout` | `tool.timeout` | warning |
| `ToolCancelled` | `tool.cancelled` | info |
| `ToolExecutionFailed` | `tool.execution_failed` | error |
| `ToolAlreadyRegistered` | `tool.already_registered` | warning |
| `ToolInvalidName` | `tool.invalid_name` | warning |

网络/协议类错误码（`NetworkError`、`AuthFailed`、`RateLimited`、`ParseError` 等）由 02 分册贡献、01 统一收录，本文不定义。`ToolLoopExceeded` 由核心域产生（01 定义），其稳定串为 `tool.loop_exceeded`，不出现在"单次工具调用"的表格里。**线程误用**（在非 Client 线程调工具类公开方法）统一返回 `ConfigInvalid`（R-7），不新增枚举项；`ToolInvalidName` 只管工具名格式与保留前缀。

### 3.4 注册、发现与注销

`ToolRegistry` 是工具的唯一真相来源，只在 **Client 线程**被读写（与 01 一致）。

| 操作 | API（精确签名） | 语义 |
| --- | --- | --- |
| 注册 | `bool registerTool(Tool *tool, Error *error = nullptr)` | 名称非法、重名、保留前缀（`axon.`）→ false；**不接管所有权** |
| 注销 | `bool unregisterTool(const QString &name, Error *error = nullptr)` | 内置工具也允许注销；不等待在途调用（见 3.1.3） |
| 开关 | `bool setToolEnabled(const QString &name, bool enabled)` | 保留实现但不可见、不可调用 |
| 查询 | `QList<ToolSpec> availableTools() const` | 返回**当前可用**工具的中立描述；"当前可用" = 已注册 ∧ 已启用 ∧ 未被配置排除（`tools.disabled` / `policy.allowedTools`），与请求 `tools` 字段同一口径 |
| 忙判定 | `bool isToolBusy(const QString &name) const` | 有在途调用时为 true，供宿主安全销毁对象 |

`ToolSpec` 是协议与工具共用的值类型，**唯一定义在 `Axon/Types.h`**（R-1，`ChatRequest.tools` 也用它）。本册只约定它的字段语义，不重复定义结构：

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `name` | `QString` | 工具名，`[A-Za-z0-9_-]{1,128}` |
| `description` | `QString` | 给模型看的一句话说明 |
| `parameters` | `QJsonObject` | 参数 JSON Schema 子集（由端口方法 `Tool::parametersSchema()` 产出） |

端口方法名 `Tool::parametersSchema()` **保留**（R-1：改名的只是值类型字段 `ToolDefinition::parametersSchema` → `ToolSpec::parameters`）。

**发现（discovery）**不做动态扫描（不扫插件目录、不 `dlopen`），就是"注册表里有什么"。理由见 9.2：动态加载会引入 ABI、版本、路径搜索三座大山，与低侵入目标冲突。

### 3.5 与 LlmProvider `tools` 字段的同步

请求组装时，核心域向注册表要"当前可用工具"快照，转成中立 `ToolSpec` 列表交给 `LlmProvider`；**线格式映射由 02 分册的适配器完成**：

| 中立字段 | OpenAI 兼容字段（DeepSeek 同构） |
| --- | --- |
| `ToolSpec.name` | `tools[].function.name` |
| `ToolSpec.description` | `tools[].function.description` |
| `ToolSpec.parameters` | `tools[].function.parameters` |
| （常量） | `tools[].type = "function"` |

约定：

1. **没有可用工具时，请求里不带 `tools` 字段**（不是空数组）。部分服务端对 `"tools": []` 会返回 400。
2. `tool_choice` 一期固定 `"auto"`，不做配置项（YAGNI）。
3. 模型返回的 `tool_calls[].function.arguments` 是**字符串**（JSON 文本），适配器负责解析为 `QJsonObject`；解析失败按 `ToolInvalidArguments` 回填，不让整轮崩掉。
4. 一次 assistant 消息里可能有 **N 个** `tool_calls`，N 个结果必须各自带正确的 `tool_call_id`，且**回填顺序与请求顺序一致**（见 7.5）。
5. **无参工具（如 `os_info`）的 `parameters` 字段也不能省略**：必须下发 `{"type":"object","properties":{}}`。省略与空对象在服务端行为不一致，02 分册已按此实现，`Tool::parametersSchema()` 返回空对象视为契约违例（注册时拒绝）。
6. **工具名约束由两侧共同拦截**：`[A-Za-z0-9_-]{1,128}`。03 在 `registerTool()` 阶段直接拒绝（`ToolInvalidName`）；02 在组装阶段对线格式再校验一次（配置类错误码）。两处都拦不冲突，属于纵深防御。
7. **`strict`（严格模式）一期默认不启用**：它需要 `/beta` 路径、全部字段进 `required`、且 `additionalProperties:false`，收益与风险都还没验证。保留为后续可选开关，不在本期承诺。

### 3.6 工具是纯执行器（与 01 的循环边界）

- 工具**不发起**下一轮请求、不读写对话历史、不感知 `maxToolRounds`。
- 核心域驱动循环：`assistant(tool_calls)` → 执行 → 追加 `tool` 消息 → 下一轮请求；达到 `maxToolRounds`（默认 5）仍有新的 `tool_calls` 时终止，报 `ErrorCode` 由 01 定义（`ToolLoopExceeded`）。
- 本分册只保证**单次调用**的契约：入参已校验、结果格式固定、失败也是消息、取消能传播、线程安全。

**执行器组件（ToolExecutor）契约**（阶段 3 评审 M-02 登记；文件路径见主文档 §11.1 的 `src/core/ToolExecutor.h`）：

- 它是**内部组件**，不是公开端口：私有头、不导出、不进 `include/Axon/`，也不出现在公开 API 签名里。
- **归属与分层（R4）**：策略判定（`ToolPolicyImpl`）与危险命令规则（`ShellCommandGuard`）是纯 QtCore 领域策略、无 I/O，位于 `src/internal/`；`ToolExecutor`（`src/core/`）直接包含 internal 头，不 include 适配器私有头。`src/adapter/tools/ToolPolicyImpl.h` 仅为兼容阶段 3 测试契约路径的转发头。
- 职责边界：**同步执行一次已通过校验与策略的工具调用** —— 填充 `ToolContext`（取消标志、围栏根、`callId`/`requestId`，通过 `Axon/Tool.h` 的 `friend class ToolExecutor;` 写私有字段）→ 调 `Tool::execute()` → 收口结果与异常（`catch (...)` 兜底为 `ToolExecutionFailed`），工具自己返回的错误码**原样保留**。
- **不做宿主确认**：不创建 `ToolApprovalReply`、不调用 `ToolApprovalHandler`、不等待应答、不设确认超时。确认链路（含 `confirmationTimeoutMs` 的 1000 ms 下限、取消时 `deleteLater`、迟到应答丢弃）属于 Request/Client 层，用例为 04 §8.3 的 **A-16**（`lib/Tests/tst_approval.cpp`）。
- 策略只做**拒绝拦截**：`DangerousCommandPolicy::Deny` 命中即 `ToolPolicyDenied` 且不执行；`AskHost`/`requireConfirmationForShell|Write` 由 Request 层先走确认，批准后执行器按"已获准"执行。
- 线程池调度与串行化**不在执行器内**（见 7.1）：执行器只保证"一次调用"的同步语义，便于单测与复用。

```mermaid
sequenceDiagram
    autonumber
    participant H as 宿主应用
    participant C as 客户端核心域
    participant R as 工具注册表
    participant P as 模型提供方
    participant D as 工具执行器
    participant T as 工具实现

    H->>C: 发起请求（消息列表）
    C->>R: 取可用工具快照
    R-->>C: 中立 ToolSpec 列表
    C->>P: 请求（含 tools 字段）
    P-->>C: assistant 消息（含 tool_calls）
    loop 每个 tool_call（默认串行）
        C->>R: 执行前二次校验（存在/启用）
        alt 未注册或已禁用
            R-->>C: 拒绝（ToolNotFound / ToolDisabled）
        else 可用
            C->>D: 提交执行（参数已校验、策略已判定）
            D->>T: 工具线程 execute()
            T-->>D: 返回 ToolResult + Error
            D-->>C: 完成事件（队列连接）
        end
        C->>C: 生成 tool 消息（content + tool_call_id）
    end
    C->>P: 下一轮请求（含全部 tool 消息）
    P-->>C: 最终回复
    C-->>H: 结果事件（流式或一次性）
```

---

## 4. 启用/禁用

### 4.1 配置驱动：被禁用就不暴露

三层含义，缺一不可：

1. **配置层**：`tools.<name>.enabled=false`（或 `tools.disabled` 列表）→ 启动时就不进"可用集合"。
2. **协议层**：被禁用工具**不进入**请求的 `tools` 字段。模型看不到它，就不会调用它——这是降低误调用率的主要手段。
3. **执行层**：即使模型幻觉出一个禁用工具名，执行前二次校验直接拒绝，返回 `ToolDisabled`，**绝不执行**。

### 4.2 运行时开关

```cpp
// 注册自定义工具（宿主自己的业务能力，对象由宿主持有）
QScopedPointer<MyQueryTool> queryTool(new MyQueryTool);
client->registerTool(queryTool.data());

// 运行中启用/禁用工具；下一个请求组装起生效（被禁用者不再进入 tools 字段）
client->setToolEnabled("shell_exec", false);
client->setToolEnabled("file_read", true);

// 彻底移除（确保没有在途调用后再销毁对象）
client->unregisterTool("shell_exec");
```

语义约定：

- **线程亲和（R-7）**：`registerTool`/`unregisterTool`/`setToolEnabled`/`availableTools`/`isToolBusy` 与 `setApiKey`/`setToolApprovalHandler` 一样**只能在 Client 线程调用**。跨线程属于使用方误用：Debug 断言；Release 下返回 `false`（查询类返回空列表）并记中文 warning，不静默排队，错误码 `ConfigInvalid`。
- **"当前可用"的定义**：已注册 ∧ 已启用 ∧ 未被配置排除（`tools.disabled` 或 `policy.allowedTools`）。`availableTools()` 返回的就是该集合；请求组装时取同一口径的快照（见 4.3），两者不会出现语义差异。
- 开关的实际生效点在"下一次请求组装"与"下一次执行前校验"。
- 关闭时**不等待、不强杀**正在执行的调用：该调用跑完，结果照常回填，但日志会标记"禁用期间完成"。
- 注销不等待在途调用；宿主须自行保证对象寿命（3.1.3）。
- 内置工具同样适用：可以关、可以注销，也可以被宿主同名工具覆盖？——**不允许覆盖**，重名直接 `ToolAlreadyRegistered`，避免"突然换实现"的隐蔽行为。

### 4.3 快照与实时校验的关系

- **暴露**（请求组装）用快照：一次请求内工具集合稳定，提示词与响应可复现；快照口径 = 已注册 ∧ 已启用 ∧ 未被 `tools.disabled`/`policy.allowedTools` 排除。
- **执行**用实时状态：请求发出后宿主可能已经关掉 `shell_exec`，此时必须按"当前已禁用"拒绝。
- `availableTools()` 查询**即时状态**（下一请求的快照口径与此相同），可用于启动自检与界面展示；它不返回已注销或已禁用项。

两者不矛盾，是纵深防御：快照保证一致性，实时校验保证安全性。取舍上"安全 > 一致"，因为安全问题的代价不可逆。

### 4.4 启用判定流程

```mermaid
flowchart TD
    A["模型返回 tool_call"] --> B{"工具名已注册？"}
    B -- 否 --> B1["拒绝：ToolNotFound<br/>回填 tool 消息 + 警告日志"]
    B -- 是 --> C{"当前已启用？"}
    C -- 否 --> C1["拒绝：ToolDisabled<br/>回填 tool 消息 + 警告日志"]
    C -- 是 --> D{"参数符合 Schema？"}
    D -- 否 --> D1["拒绝：ToolInvalidArguments"]
    D -- 是 --> E{"ToolPolicy 判定"}
    E -- 拒绝 --> E1["拒绝：ToolPolicyDenied"]
    E -- 需宿主确认 --> F["发出确认请求（ToolApprovalReply），等待应答"]
    F -- 拒绝/超时 --> F1["拒绝：ToolConfirmationDenied<br/>或 ToolConfirmationTimeout"]
    F -- 允许 --> G["提交工具线程执行"]
    E -- 允许 --> G
    G --> H["回填 ToolResult 或 Error"]
    B1 --> Z["生成 tool 消息，进入下一轮"]
    C1 --> Z
    D1 --> Z
    E1 --> Z
    F1 --> Z
    H --> Z
```

---

## 5. 安全策略

### 5.1 威胁模型

我们防的是**模型误操作**（幻觉路径、幻觉命令、被提示词注入带偏），不是**有权限的攻击者**。宿主进程本身的权限就是工具的上限；模型只能在这个上限内被"引导"。

| 威胁 | 缓解手段 | 残余 |
| --- | --- | --- |
| 读写围栏外文件 | 路径规范化 + 前缀校验（5.2） | 符号链接竞态（9.1） |
| 一次读入超大文件耗尽内存 | 大小上限 + 截断（5.3） | 无 |
| 非 UTF-8 文件产生乱码误导模型 | 显式拒绝 `ToolEncodingUnsupported` | 无 |
| 命令卡死拖垮应用 | 超时 + 进程树终止（5.4） | 无 setsid 时子进程残留 |
| 输出撑爆上下文 | 输出上限 + 截断标记（5.4） | 无 |
| 执行破坏性命令 | 危险命令规则 + 宿主确认（5.5） | 黑名单不可穷尽 |
| 通过 shell 读取环境变量里的密钥 | 环境变量白名单（5.4.4） | 宿主自定义工具仍可能泄露 |
| 密钥/敏感路径进日志 | 脱敏规则（5.7） | 宿主自己的日志不归库管 |

### 5.2 工作目录围栏与路径规范化

围栏根 `workspaceRoot` 在 `Config::validate()` 时**规范化并校验**：必须绝对路径、必须存在、必须是目录、`QFileInfo::canonicalFilePath()` 非空；不满足 → `ConfigInvalidWorkspaceRoot`（配置失败，不是警告）。

**例外：空串 = 「未配置」，不是「配置错误」**。`workspaceRoot == ""` 时 `Config::validate()` **通过**——`ConfigInvalidWorkspaceRoot` 只用于"非空但不是合法目录"的值（`Tests/tst_config.cpp` 已锁定该语义）。但此时围栏不可用：`PathGuard` 直接判定为不可用，`file_read` / `file_write` / `shell_exec` 三个内置工具**一律在执行入口失败为 `ToolPathInvalid`**（不读文件、不写文件、不启动子进程），见 2.3 的启用前提与 8.3 的 T-36。换句话说：空围栏不是"跳过安全检查"，而是"让依赖围栏的工具整体不可用"（fail-closed）。

单次路径判定的算法（`PathGuard`，私有实现；下列 1 的"空串"指**入参路径**，围栏根为空的情形见上一段）：

1. 入参路径为空串或含 `\0` → `ToolPathInvalid`。
2. 绝对路径 → 允许候选，但下一步必须落在根内；相对路径 → 拼到 `workspaceRoot` 之后。
3. `QDir::cleanPath()` 做**词法折叠**（消掉 `.` 与 `..`）。
4. `QFileInfo::canonicalFilePath()` 做**物理解析**（解开符号链接/junction）。目标不存在时（写场景），取**最近的已存在父目录**做 canonical，再把剩余路径段拼回去。
5. 前缀校验：`candidate == root` 或 `candidate.startsWith(root + '/')`；Windows/macOS 用 `Qt::CaseInsensitive` 比较，先统一分隔符为 `/`。
6. 额外拒绝（写场景）：目标本身是符号链接；路径段含 `:`（NTFS 备用数据流）；Windows 保留设备名（`CON`、`NUL`、`COM1`…）；路径段以空格或点结尾（Windows 会被静默截断）。
7. 通过后**用最终规范化路径直接打开**，不再做二次字符串拼接。

```mermaid
flowchart TD
    A["输入 path"] --> B{"空串或含 NUL？"}
    B -- 是 --> X["ToolPathInvalid"]
    B -- 否 --> C["拼到 workspaceRoot（相对）<br/>或原样（绝对）"]
    C --> D["QDir::cleanPath 词法折叠"]
    D --> E["canonicalFilePath 物理解析<br/>不存在则解析父目录"]
    E --> F{"前缀在围栏内？"}
    F -- 否 --> Y["ToolPathOutsideWorkspace"]
    F -- 是 --> G{"写场景检查<br/>符号链接/ADS/设备名/尾部空格"}
    G -- 命中 --> X
    G -- 通过 --> H["用规范化路径打开文件"]
```

围栏是**逻辑围栏**不是**权限围栏**：它防的是"模型写 `../../etc/passwd`"，不防"宿主进程本身有权访问"。这一点必须在文档和日志里说清楚，避免使用者误以为它是沙箱。

### 5.3 文件大小与编码限制

| 项 | 默认 | 硬上限（配置超限直接失败） | 行为 |
| --- | --- | --- | --- |
| 读文件大小 | 256 KiB | 4 MiB | 超过上限：读前 N 字节 + 末尾追加中文截断标记（`meta.truncated=true`），不静默截断 |
| 写文件大小 | 1 MiB | 8 MiB | 超过 → `ToolFileTooLarge`，拒绝写入 |
| 读取编码 | UTF-8（允许 BOM） | — | 用 `QTextCodec::toUnicode()` 的 `ConverterState.invalidChars` 判定非法 UTF-8；非法 → `ToolEncodingUnsupported`，**不猜 GBK**（猜错会二次污染数据） |
| 写入编码 | UTF-8 无 BOM | — | 不做换行转换（不用 `QIODevice::Text`），内容按字节原样写 |

写入用 `QSaveFile`（QtCore 自带）保证原子性：先写临时文件再 rename，避免断电/崩溃留下半个文件。`allowOverwrite` 默认 **false**，目标存在 → `ToolFileExists`（写操作不可逆，默认从严）。

### 5.4 Shell 执行

#### 5.4.1 命令构造

单一参数 `command`（字符串），经平台 shell 执行：Windows `cmd.exe /c`，Unix `/bin/sh -c`。**不提供 `program + args` 形式**（R-8，与主文档 §5.3 逐字一致）：多一种形态就多一套参数校验与注入面，而模型本来就更擅长写整条命令。这一形态是跨册唯一口径，任何分册不得再引入参数数组。

注入风险是**固有的**：命令是模型写的，而模型不可信。这正是它默认关闭、且必须过 `ToolPolicy` 的原因。

#### 5.4.2 超时与进程树终止

- 默认超时 30 s（可配，硬上限 10 min），超时 → `ToolTimeout`。
- 终止策略：先 `terminate()`，宽限 2 s，再 `kill()`，最后确保进程树收敛：
  - Windows：`QProcess::processId()` 拿 PID，`taskkill /T /F /PID <pid>` 杀掉整棵树（`QProcess::kill()` 只杀直接子进程）。
  - Unix：启动时用 `setsid` 包装，使子进程成为新进程组组长；终止时 `kill(-pid, SIGTERM)` → `SIGKILL`。`setsid` 不可用时退化为只杀直接子进程，并记一条 warning（残余风险见 9.1）。
- 取消（`ToolContext::isCancellationRequested()`）走同一套终止路径，错误码 `ToolCancelled`。

#### 5.4.3 输出上限

stdout、stderr **各自**上限默认 64 KiB（硬上限 1 MiB）。超过则保留头部 N 字节并追加中文截断标记，`meta.truncated=true`。不按行截断（按行截断会破坏 JSON 等结构化输出）。

等待循环必须**边等边排空管道**，否则子进程写满管道缓冲区会死锁（`QProcess` 最经典的坑）：

```text
循环：
  1. waitForReadyRead(100ms)
  2. 读走 stdout/stderr 的可用数据（累计计数，超限后继续读但丢弃）
  3. 检查取消标志 → 终止进程树
  4. 检查超时 → 终止进程树
  5. 进程结束则退出循环
```

#### 5.4.4 环境变量白名单（关键）

子进程**默认不继承**宿主环境变量（`shell.inheritEnv=false`）。原因：宿主进程环境里通常有 `DEEPSEEK_API_KEY`，继承后模型一条 `echo %DEEPSEEK_API_KEY%`（或 `env`）就能把密钥打印出来回填进上下文。

白名单默认值（按平台取交集，缺失的跳过）：`PATH`、`SystemRoot`、`COMSPEC`、`PATHEXT`、`TEMP`、`TMP`、`HOME`、`USERPROFILE`、`LANG`、`LC_ALL`、`SHELL`。另外无条件过滤名字匹配 `(?i)(API_KEY|TOKEN|SECRET|PASSWORD|CREDENTIAL|PRIVATE)` 的变量（白名单误配时兜底）。

#### 5.4.5 工作目录

子进程 cwd 固定为围栏根；`cwd` 参数默认**不允许**（`allowCwdOverride=false`），开启后也必须过 5.2 的路径判定。不允许 `..` 逃逸到围栏外。

### 5.5 危险命令与宿主确认钩子

#### 5.5.1 策略值对象（与 01 一致）

安全策略是**声明式值对象**，不做可插拔接口：

```cpp
namespace axon {

/// 危险命令档位
enum class DangerousCommandPolicy
{
    Deny,   ///< 命中规则即拒绝（默认）
    AskHost,///< 命中规则即请求宿主确认
    Allow   ///< 不按规则拦截（仍需宿主显式开启 shell）
};

/// 工具安全策略（值对象，随 Config 在创建 Client 时注入；不支持运行中替换，整体重配置 = 重建 Client）
struct ToolPolicy
{
    DangerousCommandPolicy dangerousCommandPolicy = DangerousCommandPolicy::Deny; ///< 危险命令档位
    bool requireConfirmationForWrite = false;   ///< 每次 file_write 都要宿主确认
    bool requireConfirmationForShell = false;   ///< 每次 shell_exec 都要宿主确认
    int confirmationTimeoutMs = 30000;          ///< 确认超时，超时按拒绝处理
    int maxToolRounds = 5;                      ///< 一轮对话内最多工具轮数（核心域用）
    QStringList allowedTools;                   ///< 非空时白名单生效，仅这些工具可用
};

} // namespace axon
```

说明：

- `ToolPolicy` 是值对象，**没有虚函数、没有回调**，可拷贝、可比较、可序列化——与 01 一致，也让"策略"能写进配置做审计。
- 需要**宿主业务判断**（"当前工程是只读模式"）的场景，一是不用策略做，二是用下面的确认应答（`ToolApprovalReply`）。
- `maxToolRounds` 放在策略里是为了让"每轮最多几次工具"和"危险命令拦住"同属一份可审计的安全配置；核心域读取它。

#### 5.5.2 异步宿主确认

库无 UI，也不能阻塞事件循环，所以确认走**异步应答对象**。公开头里**禁止 `std::function`**（C-5/R-10），用纯虚接口 `ToolApprovalReply` 代替：

```cpp
namespace axon {

/// 一次工具调用的只读信息
struct ToolCallInfo
{
    QString requestId;         ///< 所属请求
    QString callId;            ///< 本次调用
    QString toolName;          ///< 工具名
    QJsonObject arguments;     ///< 已通过 Schema 校验的参数
    QString reason;            ///< 需要确认的中文原因，如"命中危险命令规则：递归删除"
};

/// 确认应答：由**库创建并持有**，handler 只借用
class ToolApprovalReply
{
public:
    virtual ~ToolApprovalReply() = default;
    /// 只调用一次；重复调用忽略。可从任意线程调用（内部回投 Client 线程）
    virtual void complete(bool approved) = 0;
};

/// 宿主确认通道：由宿主实现并注册到 Client（库不持有所有权）
class ToolApprovalHandler
{
public:
    virtual ~ToolApprovalHandler() = default;
    /// 允许异步应答；reply 由库创建并持有：
    /// **不得 delete、不得保存裸指针跨请求**。
    /// 未注册 handler 时"需确认"一律按拒绝处理（fail-closed）。
    virtual void requestApproval(const ToolCallInfo &call, ToolApprovalReply *reply) = 0;
};

} // namespace axon
```

所有权、应答与释放（R-10，实现必须逐条满足，防泄漏与 double free）：

| 环节 | 规则 |
| --- | --- |
| 创建 | 每次"需确认"的调用由**库** `new` 一个 `ToolApprovalReply`（内部实现为 `QObject`，走 `deleteLater`） |
| 借用 | 只把裸指针传给 `requestApproval`；handler **不得 delete**、**不得跨请求保存裸指针** |
| 应答 | `complete(bool)` 只接受一次（原子置位，重复调用忽略并记 warning）；可从任意线程调用，内部 `invokeMethod` 回投 Client 线程 |
| 释放 | 以下三种情况由库 `deleteLater()`：① `complete` 被调用；② 超过 `confirmationTimeoutMs`；③ 请求被取消 |
| 迟到应答 | 超时或取消之后到达的 `complete` 直接丢弃，不重复触发释放、不再提交执行 |

挂接方式：`client->setToolApprovalHandler(handler)`（不持有所有权；只能在 Client 线程调用，R-7）。未挂接 handler 时任何"需确认"场景**立即按拒绝处理**（fail-closed），错误码 `ToolConfirmationDenied`。

```mermaid
sequenceDiagram
    autonumber
    participant C as 客户端核心域
    participant P as ToolPolicy 判定
    participant H as 宿主确认处理器
    participant R as ToolApprovalReply（库持有）
    participant D as 工具执行器

    C->>P: 判定（危险命令或写操作）
    P-->>C: 需确认（AskHost）
    C->>R: 库创建 reply
    C->>H: requestApproval(call, reply)
    Note over H: 宿主自行决定怎么问<br/>（对话框、托盘提示、直接放行）
    alt 时限内应答
        H->>R: reply->complete(true)
        R-->>C: 允许 → 提交执行
    else 宿主拒绝
        H->>R: reply->complete(false)
        R-->>C: 拒绝 → ToolConfirmationDenied
    else 超时（confirmationTimeoutMs）
        C->>C: 按拒绝处理（fail-closed）
        C->>R: deleteLater
        C->>D: 不执行，回填 ToolConfirmationTimeout
    end
    Note over C,R: 应答完成/超时/取消后统一 deleteLater
```

展示与应答分离（R-11）：`Request::toolApprovalRequested(const ToolCallInfo &)` 只用于界面提示，**不是应答通道**；应答唯一通道是 `ToolApprovalReply`。重复应答、超时后迟到的应答都只记一条 warning，不改变终态。

阶段 3 用例（04 §8.3 **A-16**，落地在 `lib/Tests/tst_approval.cpp`）逐条锁定上表：

| A-16 要点 | 断言 |
| --- | --- |
| 线程与载荷 | `toolApprovalRequested` 在 Client 线程发射；`ToolCallInfo` 的 `toolName`/`callId`/`requestId`/`reason`/`arguments` 正确 |
| 允许 / 拒绝 | `complete(true)` → 工具恰执行 1 次；`complete(false)` → 不执行 + `ToolConfirmationDenied` |
| 重复应答 | `complete()` 连调两次只生效一次，不重复执行、不崩溃 |
| 超时 | `confirmationTimeoutMs` 取**合法下限 1000 ms**（见 5.5.1），不应答 → `ToolConfirmationTimeout`、未执行、reply 随后被 `deleteLater` |
| 取消 | 等待确认期间 `Request::cancel()` → 终态 `cancelled`、reply 被 `deleteLater`、迟到 `complete()` 被忽略 |
| 未挂 handler | `setToolApprovalHandler(nullptr)` → 立即 `ToolConfirmationDenied`（fail-closed） |
| 跨线程送达 | 接收者在别的线程仍收到 `toolApprovalRequested`（`ToolCallInfo` 元类型按值传递） |

#### 5.5.3 默认危险命令规则

`dangerousCommandPolicy` 默认 `Deny`。默认规则表（正则，大小写不敏感，匹配即命中）：

| 类别 | 示例模式 |
| --- | --- |
| 递归删除 | `rm\s+-[a-z]*r[a-z]*f`、`rmdir\s+/s`、`del\s+/s`、`rd\s+/s`、`Remove-Item.*-Recurse` |
| 磁盘/分区 | `format\s+[a-z]:`、`mkfs`、`diskpart`、`dd\s+if=` |
| 关机/重启 | `shutdown`、`reboot`、`halt`、`Restart-Computer`、`Stop-Computer` |
| 远程脚本执行 | `curl[^|]*\|\s*(ba)?sh`、`wget[^|]*\|\s*(ba)?sh`、`Invoke-Expression`、`iex\s*\(`、`powershell.*-(enc|EncodedCommand)` |
| 账户/权限 | `net\s+user`、`useradd`、`passwd`、`runas`、`takeown`、`icacls` |
| 服务/计划任务/注册表 | `sc\s+(create|delete|config)`、`schtasks`、`reg\s+(add|delete)` |
| 下载器 | `bitsadmin`、`certutil.*-urlcache`、`Start-BitsTransfer` |
| 越界重定向 | 重定向目标为绝对路径或含 `..`（`>\s*[a-zA-Z]:\\`、`>>\s*/`、`>\s*\.\./`） |

**明确声明**：黑名单只能降低风险，不能证明安全（变形、别名、脚本文件都能绕过）。它存在的意义是"拦住模型最常见的破坏性幻觉"，真正的护栏是"默认关闭 + 宿主确认"。

### 5.6 默认关闭与失败即关闭（fail-closed）

所有安全相关判定的默认值都取"拒绝"：

| 判定点 | 缺省行为 |
| --- | --- |
| 内置工具未配置 | 全部关闭（与 01 一致） |
| 围栏为空 | 文件与 shell 工具不可用 |
| 未挂接确认处理器 | 需确认的场景直接拒绝 |
| 确认超时 / 重复应答 / 迟到应答 | 拒绝 |
| Schema 里不认识的关键字 | 视为无约束，但记警告（危险判定在策略层，与 Schema 无关） |

### 5.7 日志脱敏

日志用 Qt 自带的 `QLoggingCategory`（QtCore），分类：`axon.config`、`axon.tool`、`axon.policy`、`axon.shell`。格式遵循 cpp-qt-style：`[axon.tool] 中文描述`。

禁止落日志的内容：

| 内容 | 处理 |
| --- | --- |
| API 密钥 | 从不进入日志；配置打印时若出现同名字段一律替换为 `***` |
| 工具参数原文 | 默认不记（`logging.logToolArguments=false`）。需要排查时只记**长度**与**工具名**；开启后也只记前 256 字符并过滤疑似密钥（`sk-`、`Bearer `、长 base64） |
| 绝对路径 | 默认不记（`logging.logAbsolutePaths=false`），只记围栏内相对路径；开启后才记绝对路径 |
| 文件内容 | 从不记；只记字节数、是否截断 |
| shell 命令 | 默认记命令长度与是否命中危险规则，不记命令原文 |
| 环境变量值 | 从不记，只记变量名（且只在 debug 级） |

允许记的：工具名、`callId`、`requestId`、耗时、退出码、`ErrorCode`、字节数、是否截断、策略判定结果。

---

## 6. 配置设计

### 6.1 分层：文件归 example，值对象归库

```mermaid
flowchart LR
    A["config.json<br/>（仓库里的 example 维护）"] -->|"QFile 读取<br/>（example 代码）"| B["QJsonDocument"]
    B -->|"Config::fromJson<br/>（库内纯函数）"| C["axon::Config 值对象"]
    E["环境变量<br/>DEEPSEEK_API_KEY"] -->|"qgetenv + config.provider.setApiKey()<br/>（example 代码，R-3）"| C
    C -->|"Client::create(config, parent, &error)"| D["客户端内部快照"]
    F["运行期覆盖<br/>Client::setApiKey()"] --> D
```

四条硬规则：

1. **库不读文件**：不找配置文件、不读 `QStandardPaths`、不读注册表、不读 `.env`。
2. **库不读环境变量**：密钥由 example 用 `qgetenv()` 取到后写入 `Config::provider`（`ProviderConfig::setApiKey()`，R-3），再交给 `Client::create`。`apiKeyEnv` 只是**变量名**，库用它生成可读的错误提示（"未设置 API Key，请设置环境变量 DEEPSEEK_API_KEY 或调用 setApiKey"），不会去读它。
3. **值对象可拷贝、可比较、可离线构造**：测试里不碰磁盘就能造出完整配置。无全局配置、无单例（与 01 一致）。
4. **不提供 `configure()`（C-6）**：配置在 `Client::create` 时一次性注入；整体重配置 = 销毁旧 Client、重建新 Client。唯一例外是密钥：`Client::setApiKey()` 支持"首启无密钥、用户填写后继续"与运行期轮换。

`Config` 的纯函数接口（完整定义见 01 §3.3；此处**仅列本册关注的接口**，MIN-07）：

```cpp
namespace axon {

struct Config
{
    ProviderConfig provider;   ///< 后端与网络参数（语义细节见 02）
    ContextConfig context;     ///< 上下文与压缩阈值
    ToolsConfig tools;         ///< 工具开关、围栏与限制
    ToolPolicy policy;         ///< 安全策略（见 5.5.1）
    LoggingConfig logging;     ///< 日志级别与脱敏开关

    /// 默认预设（DeepSeek）：模型名、baseUrl、超时、extraBody 的唯一出处
    static Config deepSeekDefaults();

    /// 从 JSON 解析；失败返回 false 并填充 error；warnings 收集不影响加载的告警
    static bool fromJson(const QJsonObject &json, Config *out,
                         Error *error, QStringList *warnings);

    /// 独立校验（fromJson 内部也会调用）；用于手工构造值对象后的检查
    bool validate(Error *error, QStringList *warnings) const;

    /// 诊断输出；apiKey 打码为 ***（R-3）
    QJsonObject toJson() const;
};

} // namespace axon
```

### 6.2 字段全表

顶层：

| 字段 | 类型 | 默认 | 校验 |
| --- | --- | --- | --- |
| `configVersion` | int | `1` | `>1` → `ConfigUnsupportedVersion`；`<1` → 同 |
| `provider` | object | 见下 | — |
| `context` | object | 见下 | — |
| `tools` | object | 见下 | — |
| `policy` | object | 见下 | — |
| `logging` | object | 见下 | — |

`provider`（语义细节归 02，这里只定字段与默认值）：

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `type` | `"openai-compatible"` | 后端类型；未知 → `ConfigUnknownProvider` |
| `baseUrl` | `"https://api.deepseek.com"` | 类型 **QString**（R-9，非 QUrl）；必须 `https://`；`http://` 仅允许 `localhost`/`127.0.0.1`/`::1`（本地模型），否则失败 |
| `model` | `"deepseek-flash"` | 非空；`deepseek-chat` 等旧名为历史别名，仍可用，以官方当前模型名为准（见主文档 §4.2） |
| `apiKeyEnv` | `"DEEPSEEK_API_KEY"` | 仅作提示，不读取（密钥走 `ProviderConfig::setApiKey()`，见 6.5） |
| `cancelFallbackMs` | `30000` | 1000–300000；`Request::cancel()` 后等 provider 终态的兜底时长，超时由核心域强制 `cancelled()`（R-12） |
| `requestTimeoutMs` | `0` | 0–600000；`0` = 不设总时长（默认关闭，避免长回答被整体掐断） |
| `connectTimeoutMs` | `10000` | 1000–120000；建立连接超时 |
| `streamIdleTimeoutMs` | `120000` | 1000–600000；流式"无任何数据"的空闲超时，须能覆盖长回答 |
| `maxRetries` | `0` | 0–5；**v1 不内置自动重试循环**（MIN-08），字段保留；只有 `retryable`/`retryAfterMs` 供宿主决定；"已收到增量绝不重试" |
| `retryBackoffMs` | `500` | 100–10000；若将来内置重试，作指数退避基数 |
| `maxRetryBackoffMs` | `8000` | ≥ `retryBackoffMs`；同上 |
| `extraHeaders` | `{}` | 字符串键值；**禁止**在此放密钥（文档明示） |
| `extraBody` | 空 `QJsonObject` | 厂商扩展字段（`QJsonObject`）；**成员默认空**，`Config::deepSeekDefaults()` 的预设为 `{"thinking":{"type":"disabled"}}`；**裸 `Config{}` 不是预设**，宿主应显式取预设或自行填写。核心域按"预设打底、`RequestOptions::extraBody` 顶层键浅覆盖"合并后交给适配器（02 §3.2、R-9） |

> 超时与重试口径已与 02 分册对齐（01 附录 B.2 的 X1/X2）：**总时长默认关闭、连接 10 s、空闲 120 s、默认不重试**；字段名以本节为准。

`context`（字段归属本文，压缩算法归 01/02）：

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `compressThresholdTokens` | `24576` | 1024–1000000；达到阈值触发上下文压缩 |
| `keepRecentMessages` | `8` | 1–64；压缩时保留的最近消息条数 |
| `compressStrategy` | `"drop-oldest"` | 一期只支持这一种 |

`tools`：

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `workspaceRoot` | `""` | 绝对路径；为空 → 文件/shell 工具不可用 |
| `maxParallelCalls` | `1` | 1–8；同一轮多个 `tool_calls` 的并发上限 |
| `disabled` | `[]` | 工具名列表；对内置与自定义工具都生效，优先级最高 |
| `osInfo.enabled` | `false` | — |
| `osInfo.includeHostName` | `false` | 主机名属于可识别信息，默认不返回 |
| `fileRead.enabled` | `false` | — |
| `fileRead.maxBytes` | `262144` | 1024–4194304 |
| `fileWrite.enabled` | `false` | — |
| `fileWrite.maxBytes` | `1048576` | 1024–8388608 |
| `fileWrite.allowOverwrite` | `false` | 目标存在时是否覆盖 |
| `fileWrite.createParentDirs` | `false` | 是否创建父目录 |
| `shell.enabled` | `false` | — |
| `shell.timeoutMs` | `30000` | 1000–600000 |
| `shell.maxOutputBytes` | `65536` | 1024–1048576（每路输出） |
| `shell.inheritEnv` | `false` | 是否继承宿主环境 |
| `shell.envPassthrough` | 见 5.4.4 | 字符串数组；`inheritEnv=false` 时生效 |
| `shell.allowCwdOverride` | `false` | 是否允许模型指定 cwd |

`policy`（映射到 `ToolPolicy`）：

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `dangerousCommandPolicy` | `"deny"` | `deny` / `ask` / `allow` |
| `requireConfirmationForWrite` | `false` | 每次写文件都要确认 |
| `requireConfirmationForShell` | `false` | 每次执行 shell 都要确认 |
| `confirmationTimeoutMs` | `30000` | 1000–300000 |
| `maxToolRounds` | `5` | 1–20；一轮对话最多工具轮数 |
| `allowedTools` | `[]` | 非空时白名单生效 |

`logging`：

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `level` | `"info"` | `debug`/`info`/`warning`/`critical`/`off`；映射到 `axon.*` 分类的 `QLoggingCategory` 过滤规则，**不改动宿主自己的日志规则** |
| `logToolArguments` | `false` | 见 5.7 |
| `logAbsolutePaths` | `false` | 见 5.7 |

### 6.3 完整示例（example 维护的 `config.json`）

```json
{
  "configVersion": 1,
  "provider": {
    "type": "openai-compatible",
    "baseUrl": "https://api.deepseek.com",
    "model": "deepseek-flash",
    "apiKeyEnv": "DEEPSEEK_API_KEY",
    "cancelFallbackMs": 30000,
    "requestTimeoutMs": 0,
    "connectTimeoutMs": 10000,
    "streamIdleTimeoutMs": 120000,
    "maxRetries": 0,
    "retryBackoffMs": 500,
    "maxRetryBackoffMs": 8000,
    "extraHeaders": {},
    "extraBody": { "thinking": { "type": "disabled" } }
  },
  "context": {
    "compressThresholdTokens": 24576,
    "keepRecentMessages": 8,
    "compressStrategy": "drop-oldest"
  },
  "tools": {
    "workspaceRoot": "D:/work/axon-demo",
    "maxParallelCalls": 1,
    "disabled": [],
    "osInfo": {
      "enabled": true,
      "includeHostName": false
    },
    "fileRead": {
      "enabled": true,
      "maxBytes": 262144
    },
    "fileWrite": {
      "enabled": false,
      "maxBytes": 1048576,
      "allowOverwrite": false,
      "createParentDirs": false
    },
    "shell": {
      "enabled": false,
      "timeoutMs": 30000,
      "maxOutputBytes": 65536,
      "inheritEnv": false,
      "envPassthrough": ["PATH", "SystemRoot", "COMSPEC", "PATHEXT", "TEMP", "TMP", "HOME", "USERPROFILE", "LANG", "LC_ALL", "SHELL"],
      "allowCwdOverride": false
    }
  },
  "policy": {
    "dangerousCommandPolicy": "deny",
    "requireConfirmationForWrite": false,
    "requireConfirmationForShell": false,
    "confirmationTimeoutMs": 30000,
    "maxToolRounds": 5,
    "allowedTools": []
  },
  "logging": {
    "level": "info",
    "logToolArguments": false,
    "logAbsolutePaths": false
  }
}
```

example 侧的加载顺序（伪代码，阶段 5 落地；注意**没有 `configure()`**，配置只在创建时注入）：

```cpp
// 1. 读文件（example 自己的事）
QFile file("config.json");
// ... 打开失败则用 axon::Config::deepSeekDefaults() 并提示用户

// 2. 解析 JSON
const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();

// 3. 库内纯函数校验
axon::Config config;
axon::Error error;
QStringList warnings;
if (false == axon::Config::fromJson(root, &config, &error, &warnings)) {
    // 打印 error.code / error.fieldPath / error.message，启动失败
}

// 4. 密钥：example 读环境变量，写入值对象（库不读 env，JSON 不存密钥，R-3）
const QByteArray key = qgetenv(config.provider.apiKeyEnv.toUtf8());
if (false == key.isEmpty()) {
    config.provider.setApiKey(QString::fromUtf8(key));  // toJson() 会打码
}

// 5. 创建客户端：配置一次性注入
axon::Client *client = axon::Client::create(config, nullptr, &error);
if (nullptr == client) {
    // 启动失败：打印 error.message
}

// 6. 运行期覆盖（可选）：首启无密钥、用户填写后继续
client->setApiKey(QString::fromUtf8(key));
```

### 6.4 校验、默认值、版本兼容、未知字段

| 情形 | 处理 | 理由 |
| --- | --- | --- |
| 字段缺失 | 用默认值（基底 = `Config::deepSeekDefaults()`，再逐字段覆盖） | 最小可用配置（`{}` 也能跑起来：模型/地址/超时与关闭思考的 `extraBody` 全部来自预设，工具仍全关） |
| 类型错误 | **失败**，`ConfigInvalidType` | 静默纠正类型会掩盖配置错误 |
| 数值越界 | **失败**，`ConfigInvalidRange`，`fieldPath` 指明字段 | 超硬上限必须让使用者知道，不能偷偷钳制 |
| 枚举值非法 | **失败**，`ConfigInvalidValue` | 同上 |
| 未知字段 | 忽略 + `warnings` 追加一条 + debug 日志 | 向前兼容：新版本配置喂给旧库不该炸 |
| `workspaceRoot` 不存在/非目录/非绝对 | **失败**，`ConfigInvalidWorkspaceRoot` | 围栏失效比启动失败更危险 |
| `configVersion` 高于库支持 | **失败**，`ConfigUnsupportedVersion`，提示升级库 | 不猜语义 |
| `configVersion` 低于库支持 | 一期无历史版本，直接接受并警告 | 后续版本在此处加迁移 |
| `disabled` 里有未知工具名 | 警告，不失败 | 可能是给新版本预留的 |
| `allowedTools` 里有未注册工具 | 警告，不失败 | 工具可能稍后由宿主注册 |

版本兼容承诺：**值对象新增字段必须带默认值**（源码兼容）；JSON 字段只增不删不改语义；删字段或改语义时提升 `configVersion` 并在 example 侧做迁移（迁移代码归 example，不归库）。

**`fromJson()` 的默认基底是 `Config::deepSeekDefaults()`，不是裸 `Config{}`**：空 JSON `{}` 解析出的 `provider.baseUrl`/`model`/`connectTimeoutMs`/`streamIdleTimeoutMs`/`maxRetries` 与 `provider.extraBody = {"thinking":{"type":"disabled"}}` 必须与预设逐字段相同（`lib/Tests/tst_config.cpp` 的 `fromJson_emptyObject_equalsDeepSeekDefaults` 已锁定该语义）；"默认关闭思考模式"这类语义由预设承载，不由 `fromJson` 另写一份。裸 `Config{}` 只携带**字段默认值**（内置工具全关、超时/阈值默认、`extraBody` 为空对象），**不是** DeepSeek 预设（见 6.2 的 `extraBody` 行与 `Axon/Config.h` 类注释）。

### 6.5 密钥处理

密钥唯一载体是 `ProviderConfig` 值对象（R-3）；`Client::setApiKey()` 只在运行期覆盖该值（不是第二份存储），JSON 里不存密钥。

| 环节 | 规则 |
| --- | --- |
| 配置文件 | **不允许**写密钥明文；JSON 只写 `apiKeyEnv` 变量名 |
| 载体 | `ProviderConfig::setApiKey()` / `apiKey()`；**私有持有**，不新增公开数据成员 |
| 入口 | ① 创建前：example 读 env 后写入 `Config::provider`，随 `Client::create` 注入；② 运行期覆盖：`Client::setApiKey()`（首启无密钥、用户填写后继续、密钥轮换） |
| 优先级 | `Client::setApiKey()` 覆盖值对象中的值；没有其他来源（库不读 env、不读文件，避免隐藏 I/O） |
| 未设置 | **首次请求前**本地失败，返回 `ConfigMissingApiKey`（不发请求），消息带 `apiKeyEnv` 的变量名。`Config::validate()` **不强制**校验密钥，以兼容免鉴权的本地网关（R-3） |
| 存储 | 只在 `Config`/`Client` 内存中；不进 JSON、不进日志、不进 `Error` |
| 诊断 | `Config::toJson()` 把 `apiKey` 打码为 `***`；`Error.detail` 永不带密钥 |
| 轮换 | 允许运行中再次 `Client::setApiKey()`；新请求使用新值，进行中的请求不受影响 |

被否决的"库内读 env"方案见 9.2 第 10 条。

---

## 7. 异步执行

> 线程模型、事件投递机制、与 `QThread`/事件循环的总体关系以 04 分册为准；本节只定义**工具侧**的需求与契约。

### 7.1 线程模型

- 每个客户端实例持有自己的 `QThreadPool`（QtCore 自带），`maxThreadCount = max(2, tools.maxParallelCalls)`。
- **顺序由调度器保证，不由线程池保证**：默认 `maxParallelCalls=1` 时，同一轮的多个 `tool_calls` 串行提交；即使线程池有 2 个线程，也只有一个在跑。
- 同一工具实例**不并发**：执行器按工具名串行化（前一次未完成时后一次排队），工具实现无需加锁。
- 注册表、策略、配置快照只在**Client 线程**访问；工具线程只拿到 `Tool*`（生命周期由宿主保证，见 3.1.3）、参数副本、`ToolContext` 的只读句柄。
- 工具线程**禁止**碰 QWidget/QObject 父子关系（cpp-qt-style 硬规则）；要回 UI 只能通过返回结果，由库在 Client 线程发事件。

### 7.2 文件 IO

`QFile`/`QSaveFile` 是阻塞 API，但单次读写受 `maxBytes` 约束（默认 256 KiB / 1 MiB），在工具线程里耗时是毫秒级。读取时按块读（64 KiB/块）并在块间检查取消标志，避免大文件下取消无响应。不需要额外的异步 IO 抽象（Qt5 没有，`QtConcurrent` 又是额外模块）。

### 7.3 QProcess

`QProcess` 必须**在哪个线程创建就在哪个线程使用**。因此 `shell_exec` 在工具线程内部创建 `QProcess`，用 5.4.3 的轮询等待循环（`waitForReadyRead(100)`），**不用信号**——工具线程没有事件循环，信号不会派发。这也避免了"给每个工具跑一个局部事件循环"的复杂度。

### 7.4 完成、失败、取消事件

工具侧的对外事件即 `Request` 的 8 个公开信号中的 3 个（签名权威在 04 §2.2、01 §7.3；**载荷不含 `requestId`**，MIN-02）：

| 事件 | 时机 | 载荷 |
| --- | --- | --- |
| `toolCallStarted` | 通过校验与策略、即将提交执行 | `callId`、`toolName` |
| `toolCallFinished` | 执行结束（成功或失败；终态唯一） | `callId`、`ToolResult`、`Error`（`error.code == NoError` 表示成功） |
| `toolApprovalRequested` | 策略要求宿主确认（**只用于展示**） | `ToolCallInfo`（含 `reason`）；应答走 `ToolApprovalReply`，不走信号 |

约定：

- 三个信号都在 **Client 线程**投递（队列连接），宿主可以直接更新 UI。
- 每个 `toolCallStarted` 必有一个 `toolCallFinished`（取消也算完成，`ErrorCode::ToolCancelled`）；被校验/策略拦下的调用**不发 Started**，直接回填错误。
- 事件不携带工具参数原文（避免宿主日志顺手打印出敏感内容）；需要时用 `ToolCallInfo`（仅确认场景，且由库构造）。
- `toolApprovalRequested` 挂 `Request` 而不是 `Client`（一次请求内的调用，挂 `Client` 会丢上下文，R-11）。

### 7.5 并发与顺序

```mermaid
sequenceDiagram
    autonumber
    participant C as 客户端核心域
    participant S as 调度器
    participant W1 as 工具线程 1
    participant W2 as 工具线程 2
    participant P as 模型提供方

    C->>S: 提交 3 个 tool_call（A、B、C）
    Note over S: maxParallelCalls = 2
    S->>W1: A
    S->>W2: B
    W2-->>S: B 先完成（结果缓存，不回填）
    W1-->>S: A 完成
    S->>W1: C（B 完成后空出的槽位）
    W1-->>S: C 完成
    S->>S: 按 A、B、C 原始顺序组装 tool 消息
    S->>P: 下一轮请求
```

规则：

1. **并发上限**：`tools.maxParallelCalls`，默认 1（串行）。写类工具建议保持串行；只读工具可以调到 2–4。
2. **回填顺序 = 模型返回顺序**，与完成顺序无关。部分服务端对 `tool` 消息顺序敏感，且顺序稳定便于测试与复现。
3. 并发只发生在**同一轮**的多个 `tool_calls` 之间；不同请求之间不共享工具并发额度（每个客户端一个池）。
4. 并发下策略仍按调用逐个判定；一个被拒绝不影响其它。

### 7.6 取消传播

- 入口是 `Request::cancel()`（单请求）与 `Session::cancelAll()`（会话内全部在途请求）；**不再提供以请求 ID 为参数的取消接口**（MIN-02）。
- 取消后：设置该请求所有在途工具调用的取消标志；未开始的调用直接丢弃（回填 `ToolCancelled`）；已在跑的由工具轮询退出。
- 取消是**协作式**的：`shell_exec` 会在 100 ms 内响应（杀进程树）；`file_read` 在下一个 64 KiB 块边界响应；自定义工具若不检查标志，就跑到自然结束——库不强杀工具线程（强杀会破坏 Qt 对象与堆状态）。
- 若 provider 在 `provider.cancelFallbackMs`（默认 30000，R-12）内没有给出终态，核心域强制 `cancelled()` 并记 critical 日志；该兜底不复用空闲/总时长超时字段。
- 取消整轮请求时**不产生** `tool` 消息（整轮终止，历史不追加）；每条工具调用的终态仍以 `toolCallFinished(callId, result, error)` + `ToolCancelled` 收口（A7）。

---

## 8. 测试策略

### 8.1 隔离原则

| 原则 | 做法 |
| --- | --- |
| 不碰真实用户目录 | 每个用例用 `QTemporaryDir` 建独立围栏根，结束自动清理 |
| 不碰网络 | 用假提供方替代真实 HTTP；密钥用假值 `sk-test-0000` |
| 不跑破坏性命令 | 危险命令只测**判定函数**（纯字符串进、`DangerousCommandPolicy` 出），不真执行 |
| 不依赖墙钟 | 超时用短值（50–200 ms）+ `QTRY_COMPARE`/`QSignalSpy`，不用 `sleep` 断言 |
| 不依赖管理员权限 | 需要特权/平台特性的用例 `QSKIP`，并在报告里显式列出跳过项 |
| 平台差异显式化 | 路径用例按 `QSysInfo::kernelType()` 分支断言；Windows 专有规则（ADS、设备名、短名）单独一组 |

**超时值的例外**：宿主确认超时用例必须用 `ToolPolicy::confirmationTimeoutMs` 的**合法下限 1000 ms**（`ToolPolicy.h` 契约 1000～300000，见 5.5.1）。低于下限的值会被配置校验拒绝（`ConfigInvalidRange`），用例根本测不到确认链路；因此这一条用例耗时约 1 s，仍在 CTest 单用例 60 s 兜底内，不算"依赖墙钟"（断言用的是"≤ 5000 ms 有界"，不是精确耗时）。

### 8.2 假件（test double）

| 假件 | 作用 | 覆盖点 |
| --- | --- | --- |
| `FakeTool` | 可脚本化返回：立即成功、延迟 N ms、检查取消标志后返回失败、抛异常（验证兜底） | 执行器、事件顺序、取消、超时、异常边界 |
| `RecordingTool` | 记录被调用的参数与线程 ID | 线程亲和、参数传递、串行化 |
| `FakeApprovalHandler` | 按脚本允许/拒绝/不应答/重复应答，并记录回调线程与 reply 是否已被释放（`QPointer` 观察） | 确认链路、超时降级、A-16 所有权 |
| `FakeProvider` | 回放固定的 `tool_calls` 序列 | 端到端回路（不联网） |
| 预置目录树 + 符号链接（平台支持时） | 供 `PathGuard` 用例使用 | 越界、符号链接逃逸 |

### 8.3 测试矩阵

| 编号 | 用例 | 输入 | 期望 |
| --- | --- | --- | --- |
| T-01 | 默认配置工具集 | `Config{}` | 无任何工具暴露；`availableTools()` 为空；请求 JSON 无 `tools` 字段 |
| T-02 | 禁用后不暴露 | 开启 `file_read` 后 `disabled:["file_read"]` | `availableTools()` 无该项；请求 JSON 无该项 |
| T-03 | 禁用后调用被拒 | 直接投递 `file_read` 调用 | `ToolDisabled`，未发生文件读取（`RecordingTool` 未触发） |
| T-04 | 未注册工具 | 调用 `no_such_tool` | `ToolNotFound`，返回失败的 tool 消息 |
| T-05 | 参数缺失 | 缺 `path` | `ToolInvalidArguments`，不进工具线程 |
| T-06 | 参数类型错 | `path: 123` | `ToolInvalidArguments` |
| T-07 | 越界读 | `../../etc/passwd` | `ToolPathOutsideWorkspace` |
| T-08 | 绝对路径越界 | `C:/Windows/win.ini`（围栏外） | `ToolPathOutsideWorkspace` |
| T-09 | 符号链接逃逸 | 围栏内链接指向围栏外 | 拒绝（canonical 后越界） |
| T-10 | 写符号链接 | 目标是符号链接 | `ToolPathInvalid` |
| T-11 | 读超限 | 300 KiB 文件，上限 256 KiB | 成功 + 截断标记 + `meta.truncated=true` |
| T-12 | 写超限 | 内容 > `maxBytes` | `ToolFileTooLarge`，文件未创建 |
| T-13 | 覆盖保护 | 目标已存在，`allowOverwrite=false` | `ToolFileExists` |
| T-14 | 原子写 | 写入中途失败（只读目录） | 目标文件保持原内容（`QSaveFile` 生效） |
| T-15 | 非 UTF-8 | GBK 字节 | `ToolEncodingUnsupported` |
| T-16 | BOM 处理 | UTF-8 BOM 文件 | 正常读取，内容不含 BOM |
| T-17 | 危险命令判定 | 表驱动 36 行样本（31 条危险 + 5 条无害反例） | `deny` 档全部拒绝；`ask` 档全部请求确认；无害命令不得误报 |
| T-18 | 确认超时 | 需确认 + 不应答 + **1000 ms** 超时（`confirmationTimeoutMs` 合法下限） | `ToolConfirmationTimeout`，未执行；reply 被 `deleteLater`（无泄漏，R-10） |
| T-19 | 无确认处理器 | 需确认且未挂接 handler | 立即 `ToolConfirmationDenied` |
| T-20 | 确认重复应答 / 迟到应答 | `reply->complete()` 调两次；超时后再调一次 | 第二次与迟到者均忽略 + warning；不重复执行、不重复释放 |
| T-21 | Shell 超时 | 长命令，超时 200 ms | `ToolTimeout`，进程树已终止（PID 不再存活） |
| T-22 | Shell 输出上限 | 循环输出远超上限（用例取 120 KiB / 上限 4 KiB） | 截断 + `meta.truncated=true`，无死锁（用例本身有 10 s 硬超时） |
| T-23 | 环境变量隔离 | 宿主设 `DEEPSEEK_API_KEY=sk-test`，命令打印环境 | 输出不含该值 |
| T-24 | 事件顺序 | 3 个 tool_calls，并发 2 | 回填顺序 = 请求顺序；Started/Finished 成对 |
| T-25 | 取消 | 延迟工具 + `Request::cancel()`（及 `Session::cancelAll()`） | 100 ms 内收到 `ToolCancelled`；无 tool 消息回填 |
| T-26 | 日志脱敏 | 开 debug 跑 T-07/T-23 | 日志中不出现密钥、绝对路径、命令原文。阶段 3 先锁"工具层日志不得出现文件内容/密钥/围栏绝对路径"（`tst_tools_file.cpp`）；Client 级 debug 日志回归需库内 `AxonLog`（阶段 4），留阶段 5 Harness 离线验证 |
| T-27 | 配置校验 | 越界/类型错/未知字段/高版本/坏围栏/空密钥 | 依次：失败、失败、警告、失败、失败、首次请求前 `ConfigMissingApiKey` |
| T-28 | 事件线程 | 记录回调所在线程 | 全部在 Client 线程 |
| T-29 | 工具串行 | 同一工具连续两次调用（延迟 100 ms） | 第二次在第一次结束后才开始 |
| T-30 | 注销后销毁 | 在途调用时 `isToolBusy` 为 true，注销后销毁 | 不崩溃；无新调用分发到已注销工具 |
| T-31 | 工具循环上限 | `maxToolRounds=3`，模型持续返回 tool_calls | 第 3 轮后终止，错误码 `ToolLoopExceeded`（01 定义） |
| T-32 | 跨线程误用 | 工作线程调 `setToolEnabled`/`registerTool`/`availableTools` | Debug 断言；Release 返回 false/空 + warning，错误码 `ConfigInvalid`，不崩溃 |

阶段 3 增补（评审 M-03；编号延续本册，不改动 01/04 的 A 类编号）：

| 编号 | 用例 | 输入 | 期望 |
| --- | --- | --- | --- |
| T-33 | `os_info` 元信息契约 | `OsInfoTool`（默认配置） | `name()=="os_info"`；描述非空；`parametersSchema()` = `{"type":"object","properties":{}}`（**不得省略** `properties`）；结果 `meta` 含 `os`/`version`/`arch`；默认不含主机名 |
| T-34 | Shell 结果文本 | `shell_exec` 执行 `exit 3` | 命令结束即执行成功（`NoError`），文本含「退出码」与退出码值，模型据此判断成败 |
| T-35 | 写文件缺父目录 | `createParentDirs=false` + `sub/dir/a.txt` | `ToolIoError`，不创建任何目录/文件；`createParentDirs=true` 时成功 |
| T-36 | 空围栏 fail-closed | `workspaceRoot=""` 且启用 `file_read`/`file_write`/`shell_exec` | 一律 `ToolPathInvalid`（不给模型"读到当前目录"的意外能力） |

确认应答所有权（`complete()` 只生效一次、超时/取消后 `deleteLater`、未挂 handler 立即拒绝、跨线程送达）是跨册用例 **A-16**（04 §8.3/§8.5），本册不重复编号，断言与本册 5.5.2 的所有权表一致，落地在 `lib/Tests/tst_approval.cpp`。

### 8.4 平台差异与跳过

- Windows 专有：ADS、保留设备名、`taskkill /T` 进程树、大小写不敏感路径。
- Unix 专有：`setsid` 可用性、`/bin/sh` 行为、符号链接。
- 跳过项必须在测试输出里打印 `QSKIP` 原因，不允许静默不跑。

---

## 9. 风险与被否决方案

### 9.1 残余风险（已知边界，不打算在阶段 1 解决）

| 风险 | 说明 | 缓解 / 后续 |
| --- | --- | --- |
| 不是沙箱 | 围栏是逻辑路径检查；宿主进程的权限就是工具的上限；shell 可外发数据（`curl` 上传文件） | 默认全关；宿主可自行在策略里约束；文档显著声明 |
| 检查与打开的竞态（TOCTOU） | 校验通过后、打开前，路径被替换成符号链接 | 用 canonical 路径直接打开；写操作拒绝符号链接；时间窗口极小。彻底解决需要 `openat`/`O_NOFOLLOW` 等平台 API，超出跨平台成本 |
| 危险命令黑名单不可穷尽 | 变形、别名、脚本文件可绕过 | 默认 `deny` + 默认关闭 + 宿主确认；不承诺"安全" |
| 进程树终止不完整 | Unix 无 `setsid` 时只杀直接子进程；Windows 下 `taskkill` 可能失败（权限/已退出） | 记 warning；超时后仍可能残留孙进程 |
| 环境变量泄露 | 白名单已覆盖常见密钥名，但宿主自定义工具可能自己泄露 | 文档约束；工具作者责任 |
| 工具对象寿命由宿主管理 | 注册表不持有对象；在途调用中销毁即悬空 | `isToolBusy()` + 文档硬约束 + debug 断言；不改为 `shared_ptr`（与 01 的所有权约定冲突） |
| 工具结果撑爆上下文 | 单结果有上限，但多次调用累积仍可能超 | 上下文压缩阈值（6.2）兜底 |
| 模型不遵守 Schema | 传错参数、幻觉工具名 | 校验 + 错误回填让模型自纠；不保证成功 |
| 密钥在内存中 | `QString` 不擦除内存 | 不做内存擦除（成本/收益不成立）；进程内存本就不可信 |

### 9.2 被否决方案

| 编号 | 方案 | 否决理由 |
| --- | --- | --- |
| R1 | 完整操作系统沙箱（Windows AppContainer/Job Object、Linux seccomp/namespace） | 跨平台三套实现、与 Qt5 兼容性差、需要提权或安装器配合，远超"低侵入库"的职责；用"围栏 + 默认关闭 + 宿主确认"替代 |
| R2 | 内嵌脚本沙箱（Lua/QuickJS 执行工具） | 引入第三方依赖，违反"公开头文件仅 QtCore、最小依赖"；且脚本沙箱本身也有逃逸面 |
| R3 | 完整 JSON Schema 校验器（第三方库或自研全量） | Qt5 无实现；全量实现是几百行且大部分关键字内置工具用不到；只做子集（3.2） |
| R4 | 阻塞式宿主确认（库内 `QDialog::exec()`） | 库无 UI、依赖 Widgets、阻塞事件循环；改异步 `ToolApprovalHandler`（5.5.2） |
| R5 | 工具输出流式回填给模型 | `tool` 消息是一次性文本，流式对模型无意义；只增加状态机 |
| R6 | 自动发现配置文件（`QStandardPaths`/`QSettings`/环境变量/注册表） | 违反"配置由 example 维护"，且让库行为依赖运行环境，不可测、不可复现 |
| R7 | 每个工具自建 `QThread` + 局部事件循环 | 线程生命周期与退出顺序难管；`QThreadPool` + 轮询等待足够 |
| R8 | `Tool` 直接返回 OpenAI 线格式 JSON | 工具层耦合协议，换后端就要改工具；改中立 `ToolSpec` + 适配器映射（3.5） |
| R9 | 异步 `Tool` 端口（`execute(args, callback)`） | 每个工具都变成状态机，取消/超时/并发要各写一遍；同步端口 + 执行器回调更省（3.1.1） |
| R10 | 库内读环境变量取密钥 | 隐藏 I/O、不可测、与"库不读外部环境"的约束冲突；改 example 读后写入 `ProviderConfig::setApiKey()`（值对象携带），`Client::setApiKey()` 仅作运行期覆盖（6.5） |
| R11 | 把 `list_dir`/`env_get`/`process_*` 塞进 MVP | YAGNI，见 2.2；工具数量本身就是攻击面与提示词成本 |
| R12 | 允许 `workspaceRoot` 为空时"不限制路径" | 最危险的默认值；改为一律不可用（fail-closed） |
| R13 | `ToolPolicy` 做成可插拔接口 `IToolPolicy` | 与 01 的"值对象"约定冲突；声明式规则可审计、可序列化、可进配置；需要业务判断时用确认应答 `ToolApprovalReply`（5.5.2） |
| R14 | 注册表持有 `std::shared_ptr<Tool>` | 与 01 的"所有权归应用"约定冲突；改为裸指针 + `isToolBusy()` 生命周期契约 |
| R15 | 允许宿主同名工具覆盖内置工具 | "突然换实现"的隐蔽行为；重名即 `ToolAlreadyRegistered` |

---

## 10. 待定项与演进

| 待定项 | 当前决定 | 何时重议 |
| --- | --- | --- |
| 工具结果是否统一为 JSON 字符串 | 一期纯文本 + 中文错误前缀 | 出现需要结构化结果的真实场景 |
| `file_edit`（按行/按段替换） | 不做 | 出现代码生成类需求 |
| `list_dir` | 不做 | 出现模型自主探索目录的需求 |
| 每工具独立并发额度 | 统一 `maxParallelCalls` | 出现慢工具拖累快工具的场景 |
| 工具级超时（除 shell 外） | 只有 shell 有超时；文件工具靠大小上限 | 出现会长时间阻塞的自定义工具 |
| 配置热重载 | 不做；**不提供 `configure()`**，整体重配置 = 重建 Client（C-6） | 宿主提出需求 |
| 结构化日志（JSON 行） | 不做，用 `QLoggingCategory` | 宿主接入集中日志系统时 |
| `ToolApprovalHandler` 是否支持"记住本次选择" | 不做，每次调用都问 | 宿主反馈打扰过多 |

---

## 附录 A：需求覆盖对照

| 任务要求 | 章节 |
| --- | --- |
| 1 内置工具清单与逐项取舍 | 2.1、2.2、2.3 |
| 2 `Tool` 端口、注册/发现、与 `tools` 字段同步 | 3.1–3.6 |
| 3 启用/禁用（配置驱动 + 运行时 + 拒绝语义） | 4.1–4.4 |
| 4 安全策略（围栏、规范化、大小/编码、超时/进程树、输出上限、策略钩子、默认关闭、日志脱敏） | 5.1–5.7 |
| 5 配置设计（JSON 字段、example 传入、校验/默认值/版本/未知字段） | 6.1–6.5 |
| 6 异步执行（不阻塞、事件回传、并发与顺序） | 7.1–7.6 |
| 7 测试策略（临时目录、假执行器、危险命令隔离） | 8.1–8.4 |
| 8 风险与被否决方案 | 9.1、9.2 |
