# 04 · Qt 异步、线程模型与 QtCore-only 头文件

> 分册编号：04（阶段 1 设计文档；按阶段 1 复评意见与主文档 §12.4 的 R-1～R-14 裁决回写，已评审）
> 作者：qt-async（Qt 异步与线程设计）
> 上游：[01 架构与公共 API](01-architecture_zh.md) 定命名与公开面；[02 协议与多后端适配](02-protocol_zh.md) 定协议/SSE 语义；[03 工具系统与配置](03-tools-config_zh.md) 定工具语义；[主设计文档 §12.4](../design_zh.md) 是跨分册唯一口径。
> 权威边界：**线程实现、事件投递机制、信号发射线程、超时器落点、QtTest 异步验证以本分册为准**（与 01 末尾"冲突处理"一致）；公共 API 命名以 01 为准，协议字段以 02 为准，工具策略以 03 为准。
> 硬约束：Qt 5.12.6+ / C++11；公开头文件只 include QtCore；实现细节尽量放 `.cpp`；本阶段不写代码、不编译、不执行 git。

本分册回答四个问题：

1. **公开头文件能看见什么**：QtCore-only 白名单、pimpl（Pointer to Implementation，编译防火墙）写法、二进制接口（ABI，Application Binary Interface）边界。
2. **异步结果怎么交给使用方**：信号槽（signals and slots）与回调接口（callback interface）的分工、公开信号清单、终态唯一性。
3. **哪段代码跑在哪个线程**：线程亲和（thread affinity）、事件循环（event loop）、跨线程投递、取消与析构顺序。
4. **流式与工具执行如何不阻塞、不重入**：服务端推送事件（SSE，Server-Sent Events）分片链路、合并节流、背压（backpressure）、工具线程池、超时与协作式取消（cooperative cancellation）。

术语首次出现均带英文括号；图中文字一律中文；代码片段为设计示意，不参与编译，风格遵循 cpp-qt-style：新式 `connect`、指针显式与 `nullptr` 比较、控制流必带大括号、成员 `m_`/指针 `m_p` 前缀、中文 Doxygen 注释、日志带模块标识。

---

## 0. 决策摘要与线程裁决

### 0.1 五条铁律

| 编号 | 铁律 | 说明 |
| --- | --- | --- |
| Q1 | 公开头只 include QtCore，且不出现"实现细节类型" | `QtNetwork`、`QProcess`、`QThread`、`QTimer`、`QEventLoop` 即使属于 QtCore 模块，也不进公开头 |
| Q2 | 库不建网络线程，只建"每 Client 一个工具线程池" | 网络走 `QNetworkAccessManager`（QNAM）事件驱动；工具走 `QThreadPool`；无 `QThread` 子类、无每请求线程 |
| Q3 | 公开信号只在 Client 所属线程发射，且不在网络回调栈帧里发射 | 适配器事件先经 `QMetaObject::invokeMethod(..., Qt::QueuedConnection)` 排队，再进核心域状态机，最后发信号 |
| Q4 | 终态唯一：`finished` XOR `failed` XOR `cancelled`，各至多一次；终态后自动 `deleteLater()` | 单一收口函数 + 状态机；终态后所有迟到事件丢弃 |
| Q5 | 库内不阻塞调用方线程、不嵌套事件循环、不安装全局消息处理器 | 唯一"受控阻塞"是 Client 析构时的工具池宽限等待（有上限、有日志） |

### 0.2 决策摘要

| 议题 | 决策 | 理由 |
| --- | --- | --- |
| 异步出口 | `QObject` 信号槽（对应用）；纯虚端口回调（对适配器实现者） | 应用侧零学习成本、可用 `QSignalSpy` 测试、接收者生命周期由 Qt 管理 |
| 事件投递 | 一律 `invokeMethod` 队列化到 Client 线程（即使同线程也排队；`started` 同样队列投递） | 避免在 `readyRead` 栈帧里重入（reentrancy）业务代码（用户可能在增量槽里 `cancel`），并保证 `send()` 后 `connect` 不丢信号（R-6） |
| 公开头 | QtCore-only + pimpl + 前置声明 | 使用方编译单元不被拖入 QtNetwork，ABI 隔离 |
| 网络归属 | 内置 provider 与其 QNAM 都属 Client 线程，QNAM 每 provider 一个、惰性创建 | QNAM 本身异步；解析是微秒级，无需额外线程 |
| 工具归属 | 每 Client 一个 `QThreadPool`，`maxThreadCount = max(2, maxParallelCalls)`；工具端口同步、工具线程内允许阻塞 | 与 03 一致；超时/取消/并发集中到执行器一处 |
| 流式节流 | 核心域合并 16 ms 或满 8 KiB 立即冲刷；`finished`/`failed` 前强制冲刷；取消时**丢弃待发**增量 | 逐 token 发信号的代价在 UI 重排，不在 CPU |
| 取消 | 同步置位 `Cancelling` + 异步 `abort` + `provider.cancelFallbackMs`（默认 30000 ms）兜底定时器 | 核心域实现，满足"最迟 `cancelFallbackMs` 内必进 `cancelled()`"（R-12）；不复用空闲/总时长超时 |
| 超时 | 连接/空闲超时在适配器（02）；总超时在核心域 Request（01，覆盖工具循环） | 各管一段，不重复计时 |
| 异常 | 公共边界 `try/catch(...)` 收口：有 Request 可承载终态的入口 → `failed(InternalError)`，无 Request 的入口 → `nullptr`/默认值 + 中文 warning（不产生终态）；工具边界兜底为 `ToolExecutionFailed`；核心域不抛 | 01 E2 + 03 §3.1.4；异常不穿透 Qt 事件循环；v1 要求启用异常（Qt 默认） |
| 测试 | QtTest + `QSignalSpy`/`QTRY_*` + 假 Provider/假 Transport/假工具；禁止 `sleep` | 毫秒级、可重复、无网络 |

### 0.3 线程裁决（已由 01 按 R 表采纳）

01 初稿的 §3.2 时序图与 §4.6 曾写"库内自管 worker 线程，Request 投递网络任务（QueuedConnection）"；主文档 §12.4 的 R 表回写后，01 §7.3 已明确"不设网络线程"、工具端口以 03 为准、三层超时职责划分按 04。对应关系：

| 编号 | 01 初稿表述 | 04 裁决（现行口径） | 01 回写状态 |
| --- | --- | --- | --- |
| T1 | 库内自管网络 worker 线程 | **不设网络线程**。内置 provider + QNAM 在 Client 线程，靠事件循环异步；库内唯一自管线程是工具线程池 | 已采纳（01 §7.3 线程裁决） |
| T2 | 工具 `execute` 立即返回、结果回调 | 按 03 §3.1：**端口同步**（工具线程执行、允许阻塞），完成回调属执行器 | 已采纳（01 §7.3 工具端口以 03 为准） |
| T3 | 总时长超时字段在核心域 | 保留在核心域（覆盖工具循环，`requestTimeoutMs` 默认 0 = 关闭）；适配器只做连接/空闲超时（02 §7.3） | 已采纳（01 §3.5 职责划分按 04） |
| T4 | `Client::create` 第二个重载 | 改名 `Client::createWithProvider`，避免 `nullptr` 实参重载歧义（R-14/MIN-04） | 已采纳（01 §5.3） |

04 正文按上述现行口径书写；若 01 后续再改，以主文档 §12.4 的 R 表为准。

---

## 1. 公开头文件：白名单、pimpl 与 ABI

### 1.1 硬约束

- 公开头目录：`lib/Axon/include/Axon/*.h`；私有头目录：`lib/Axon/src/**`，**不安装、不随库导出**。
- 公开头只允许 `#include <QtCore/...>`；`QtNetwork`、`QtWidgets`、`QtGui`、`QtQuick`、`QtConcurrent` 一律禁止。
- `QProcess`、`QFile`、`QThread`、`QThreadPool`、`QMutex`、`QEventLoop`、`QTimer`、`QLoggingCategory` **属于 QtCore 模块但属于实现细节**，同样禁止出现在公开头。约束的是"暴露面"，不是"模块归属"。
- 公开头必须自包含（单独作为一个翻译单元（TU，Translation Unit）可编译），不依赖包含顺序。
- 公开头不写实现：唯一例外是 `Q_DECLARE_PRIVATE` 生成的平凡访问器、moc 生成的代码，以及**端口基类的纯虚析构**（`virtual ~LlmProvider() = default;`，无数据成员、ABI 稳定；R-13/MIN-11）。**pimpl 类析构一律在 `.cpp` 定义**，不允许内联。
- 公开 API 不出现 STL 类型（`std::string`/`std::vector`/`std::function` 等），避免 STL ABI 与编译依赖。

### 1.2 允许清单（与 01 §5.1 对齐）

| 允许的 QtCore 头/类型 | 用途 | 出现位置 |
| --- | --- | --- |
| `<QtCore/QObject>`、`<QtCore/qobjectdefs.h>` | 信号槽、`Q_OBJECT`、`Q_DECLARE_METATYPE` | `Client.h`/`Session.h`/`Request.h`/`LlmProvider.h`（`ILlmSink`） |
| `<QtCore/QString>`、`<QtCore/QStringList>` | 文本、列表 | 值类型与信号参数 |
| `<QtCore/QByteArray>` | 二进制/编码数据（如工具返回值） | `Tool.h`、`Types.h` |
| `<QtCore/QJsonObject>`、`<QtCore/QJsonValue>`、`<QtCore/QJsonArray>` | 工具参数与 JSON 载体 | `Tool.h`、`Types.h`、`ProviderConfig.h` |
| `<QtCore/QList>`、`<QtCore/QVector>` | 消息与工具调用列表 | `Types.h`、`Session.h` |
| `<QtCore/QHash>`、`<QtCore/QMap>` | 工具开关表、附加请求头 | `Config.h`、`ProviderConfig.h` |
| `<QtCore/QVariant>` | 元类型擦除（仅在确需时） | 值类型 |
| `<QtCore/QMetaType>` | 跨线程信号所需的类型注册 | 值类型头（`Q_DECLARE_METATYPE`） |
| `<QtCore/QDateTime>` | 消息时间戳 | `Types.h` |
| `<QtCore/QUrl>` | **不使用**：`baseUrl` 为 `QString`（R-9）；其余字段无 URL 语义 | — |
| `<QtCore/QScopedPointer>` | pimpl | `Client.h`/`Session.h`/`Request.h`/`Tool.h`（`ToolContext`） |
| `<QtCore/QSharedPointer>` | 真正需要共享所有权时（本设计**不在公开签名使用**） | 原则上不出现 |
| `<QtCore/QExplicitlySharedDataPointer>` | 值类型隐式共享（implicit sharing，如 `ChatMessage`） | `Types.h` |
| `<QtCore/QtGlobal>` | 导出宏、`Q_UNUSED` 等 | `Export.h` |

**include 预算**：每个公开头直接 include 的 Qt 模块头 ≤ 6 个（如 `Request.h` 的 `QJsonObject`/`QObject`/`QScopedPointer`/`QString`/`QStringList`，按 include-what-you-use 显式写出，不依赖传递包含）；值类型头（`Types.h`/`Error.h`/`ProviderConfig.h`）允许被其他公开头 include（它们本身很薄、只依赖 QtCore）。

> 13 个公开头与类型归属以主文档 §3.1 为准：`Types.h`（`ChatMessage`/`ToolSpec`/`ChatRequest`/`Response` 等）、`Error.h`、`ProviderConfig.h`、`Config.h`、`ToolPolicy.h`、`Tool.h`（`Tool`/`ToolContext`/`ToolResult`/`ToolCallInfo`/`ToolApproval*`）、`LlmProvider.h`、`Client.h`、`Session.h`、`Request.h`、`Export.h`、`Version.h`、`Axon.h`。04 的示例与守卫清单统一使用上述头名（C-7/R-1）。

### 1.3 禁止清单

| 禁止 | 替代写法 |
| --- | --- |
| `QtNetwork/*`（`QNetworkAccessManager`、`QNetworkReply`、`QSslError`） | 只出现在 `src/adapter/net/` 的 `.cpp` 与私有头 |
| `QProcess`（属 QtCore，但属 I/O） | 只出现在 `src/adapter/tools/ShellExecTool.cpp` |
| `QFile`/`QDir`/`QFileInfo`/`QSaveFile`/`QSettings`/`QStandardPaths` | 核心域零 I/O；文件操作只在工具实现与 example |
| `QThread`/`QThreadPool`/`QMutex`/`QSemaphore`/`QWaitCondition`/`QEventLoop`/`QTimer`/`QElapsedTimer` | 只出现在 `src/` 私有头与 `.cpp` |
| `QLoggingCategory` | 日志封装在 `src/internal/AxonLog.h`（私有） |
| `QtGui/*`、`QtWidgets/*`、`QtQuick/*`、`QtConcurrent/*` | 库不依赖界面/并发模块 |
| `QTcpSocket`/`QLocalSocket`/`QUdpSocket` | 传输只在适配器内部 |
| STL 容器、`std::function`、`std::shared_ptr` 出现在公开签名 | 用 Qt 容器、纯虚端口、`QScopedPointer` |
| 任何 `src/` 私有头 | 公开头必须自洽 |

> 补充：`ILlmSink`（02 §2.1）是公开头里唯一的 `QObject` 回调接口，它**只给 `LlmProvider` 实现者用**，应用侧不直接使用；它继承 `QObject` 的唯一理由是队列投递需要 context object（见 3.4）。

### 1.4 include 规则

- 显式 include 具体头：`#include <QtCore/QObject>`，禁止 `<QtCore>`、`<QtCore/QtCore>` 聚合头。
- 顺序：自身头 → Qt 头（字母序）→ 项目头；每类之间空行（`.clang-format` 已定）。
- 公开头不写 `using namespace`，不定义宏（除 include guard 与 `AXON_EXPORT`）。
- 公开头不放默认参数以外的便利实现；`inline` 仅限平凡访问器；**端口基类纯虚析构可内联**（R-13），pimpl 类析构必须 `.cpp`。
- 公开头中的信号参数用**完全限定类型**（`const axon::Error &`），避免 moc 解析歧义。

### 1.5 pimpl 具体写法

三段式：公开头只留声明与 `d_ptr`；私有头放实现数据；`.cpp` 定义析构与实现。

**公开头（`include/Axon/Request.h`，示意）**

```cpp
#ifndef AXON_REQUEST_H
#define AXON_REQUEST_H

#include <QtCore/QObject>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>

#include <Axon/Export.h>
#include <Axon/Error.h>
#include <Axon/Tool.h>      // ToolCallInfo（toolApprovalRequested 信号参数）
#include <Axon/Types.h>     // Response / ChatMessage 等值类型

namespace axon {

class RequestPrivate;   ///< 私有实现（impl），定义在 src/core/private/Request_p.h
class Session;          ///< 前置声明：Request 只能由 Session::send 创建

/// @brief 一次请求（一轮对话回合）的异步事件源。
/// 线程亲和：对象属于创建它的线程（即 Client 所属线程），该线程必须有事件循环。
/// 终态后自动 deleteLater()，使用方持有的裸指针仅在终态前有效。
class AXON_EXPORT Request : public QObject
{
    Q_OBJECT
    Q_DECLARE_PRIVATE(Request)
    Q_DISABLE_COPY(Request)

public:
    /// @brief 请求状态；终态三选一。
    enum class State
    {
        Created,    ///< 已创建，尚未发出
        Running,    ///< 运行中（取消中对外仍显示 Running，见 3.5）
        Finished,   ///< 成功终态
        Failed,     ///< 失败终态
        Cancelled   ///< 取消终态
    };

    ~Request() override;          ///< 必须在 .cpp 定义，见 1.5 的坑 1
    State state() const;
    bool isActive() const;        ///< Created 或 Running（终态后 false）
    void cancel();                ///< 幂等；终态后无效

signals:
    void started();
    void delta(const QString &text);
    void toolCallStarted(const QString &callId, const QString &toolName);
    void toolCallFinished(const QString &callId, const axon::ToolResult &result,
                          const axon::Error &error);
    void toolApprovalRequested(const axon::ToolCallInfo &info);  ///< 只做展示；应答走 ToolApprovalHandler
    void finished(const axon::Response &response);
    void failed(const axon::Error &error);
    void cancelled();

private:
    friend class Session;
    explicit Request(QObject *parent);
    QScopedPointer<RequestPrivate> d_ptr;   ///< 私有实现（独占所有权）
};

} // namespace axon
#endif // AXON_REQUEST_H
```

**私有头（`src/core/private/Request_p.h`，不进安装包，可 include QtNetwork；命名按 R-13）**

```cpp
#ifndef AXON_REQUEST_P_H
#define AXON_REQUEST_P_H

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QString>
#include <QtCore/QTimer>

#include <QtNetwork/QNetworkReply>      // 允许：私有头

#include <Axon/Request.h>

namespace axon {

class RequestPrivate
{
    Q_DECLARE_PUBLIC(Request)
public:
    explicit RequestPrivate(Request *q);
    ~RequestPrivate();

    void appendDelta(const QString &text);       ///< 合并增量
    void flushDelta();                           ///< 发射合并后的 delta
    void finishWithResponse(const Response &response);
    void finishWithError(const Error &error);
    void finishWithCancelled();

private:
    Request *const q_ptr;                        ///< 公开对象（非拥有）
    QTimer m_flushTimer;                         ///< 单次定时器：合并冲刷
    QString m_pendingDelta;                      ///< 待发增量（仅 Client 线程访问）
    Request::State m_internalState = Request::State::Created;  ///< 内部状态机（含 Cancelling 过渡）
    bool m_terminalEmitted = false;              ///< 终态唯一性守卫
    // provider 句柄、超时器、工具取消标志等
};

} // namespace axon
#endif // AXON_REQUEST_P_H
```

**`.cpp` 析构与实现**

```cpp
// src/core/Request.cpp
Request::Request(QObject *parent)
    : QObject(parent)
    , d_ptr(new RequestPrivate(this))
{
}

Request::~Request() = default;   // 这里能看到完整类型 RequestPrivate，QScopedPointer 才可析构
```

**六个必须知道的坑**

| 编号 | 坑 | 说明与对策 |
| --- | --- | --- |
| P1 | 析构函数不能写在头里 `= default` | `QScopedPointer<Private>` 的析构要求 `Private` 完整；头里定义会在使用方 TU 实例化并编译失败。析构必须 `.cpp` 定义 |
| P2 | `d_ptr` 名字不能改 | `Q_DECLARE_PRIVATE`/`Q_D` 宏假定成员名 `d_ptr` 且类型可 `qGetPtrHelper` |
| P3 | 私有类不加 `Q_OBJECT` | 私有类不是 `QObject`、没有信号；避免私有头进 moc 扫描。若私有类必须发信号，改用 `invokeMethod` + 回调 |
| P4 | 公开类不做虚继承、不加 public 虚函数 | pimpl 类的 ABI 承诺是"同主版本稳定"（01 §5.4）；新增虚函数会破 vtable |
| P5 | `Q_DISABLE_COPY` 显式写上 | `QObject` 本身不可拷贝，但显式声明能阻止"移动/拷贝"误用，且与 01 代码风格一致 |
| P6 | 端口基类的内联虚析构不要照搬到 pimpl 类 | 端口（`LlmProvider`/`Tool`）无数据成员，`virtual ~LlmProvider() = default;` 可内联（R-13/MIN-11）；`Request`/`Client`/`Session`/`ToolContext` 的析构必须在 `.cpp`，否则 `QScopedPointer<Private>` 需要完整类型而编译失败 |

**`ToolContext` 的 pimpl（MIN-05）**：它是公开头里的执行上下文，含取消标志与只读快照，**不可拷贝**，析构必须在 `.cpp`：

```cpp
// Axon/Tool.h（片段）
class ToolContextPrivate;   ///< 私有实现（impl），定义在库内私有头，不进公开头

class ToolContext
{
public:
    ToolContext();
    ~ToolContext();                        ///< 析构在 .cpp（QScopedPointer 需要完整类型）
    Q_DISABLE_COPY(ToolContext)

    bool isCancellationRequested() const;  ///< 长循环中周期性检查
    QString workspaceRoot() const;
    QString callId() const;
    QString requestId() const;

private:
    QScopedPointer<ToolContextPrivate> d_ptr;  ///< 实现细节不进公开头
};
```

取消标志用 `QAtomicInt`（工具线程读、Client 线程写）；其余字段创建后只读，因此工具线程读取无需加锁。

### 1.6 元类型（metatype）与跨线程信号注册

- 信号参数是值类型（`Error`/`Response`/`ToolResult`/`ToolCallInfo`），若使用方把接收者放到别的线程，Qt 需要知道这些类型的元类型，否则 `QueuedConnection` 会报 "Cannot queue arguments of type ..." 并丢事件。
- 对策：在值类型头写 `Q_DECLARE_METATYPE(axon::Error)` 等；在 `Client::create` 与 `Client::createWithProvider` 内统一 `qRegisterMetaType`（幂等，可重复调用）。
- 不在公开头写 `qRegisterMetaType` 调用（那是实现）；`Q_DECLARE_METATYPE` 需要 `<QtCore/QMetaType>`，属于允许清单。
- 自定义 provider 只通过 `ILlmSink` 的虚函数交付事件（不是信号），**不需要**元类型注册；只有公开信号需要。
- `Client::createWithProvider` 的命名用于区分"注入自定义 provider"与默认工厂，避免 `nullptr` 实参造成重载歧义（R-14/MIN-04）；两者都要做同一套元类型注册与事件循环检查。

```cpp
// src/core/Client.cpp（示意）
static void registerAxonMetaTypes()
{
    static bool registered = false;          ///< 幂等守卫
    if (true == registered) {
        return;
    }
    registered = true;
    qRegisterMetaType<axon::Error>("axon::Error");
    qRegisterMetaType<axon::Response>("axon::Response");
    qRegisterMetaType<axon::ToolResult>("axon::ToolResult");
    qRegisterMetaType<axon::ToolCallInfo>("axon::ToolCallInfo");
}
```

### 1.7 ABI 与编译依赖最小化

| 项 | 决策 |
| --- | --- |
| 符号可见性 | 默认隐藏；仅 `AXON_EXPORT` 导出（Windows `Q_DECL_EXPORT/IMPORT`，GCC `-fvisibility=hidden`） |
| 公开类布局 | `QObject` 子类（`Client`/`Session`/`Request`）为 QObject + 一个 `d_ptr`；`ToolContext` 为值类 + 一个 `d_ptr`；私有成员增删不改公开头 |
| 值类型 | `Config`/`Error`/`ChatMessage`/`Response`/`ToolResult`/`ToolSpec` **不承诺跨版本二进制兼容**（01 §5.4）；源码集成模式下用同版本头重编 |
| 端口 | `LlmProvider`/`Tool` 为纯虚接口，同主版本不增删纯虚函数；**纯虚析构允许内联**（R-13/MIN-11） |
| 内联 | 公开头不写实现（除平凡访问器、`Q_DECLARE_PRIVATE`、端口纯虚析构） |
| 依赖传递 | 动态库：使用方只链接 `Axon`（`Qt5::Network` 为 PRIVATE，不暴露头）；静态库：CMake 以 `$<LINK_ONLY:Qt5::Network>` 传递链接需求，使用方**链接期**需要 Network 库，**编译期**不需要 Network 头 |
| 版本 | `AXON_VERSION` 宏 + `axon::version()`（01 §5.4） |

量化验收（阶段 2/3 用守卫脚本落地，见 1.8）：

- 公开头共 **13 个**（主文档 §3.1）：`Export.h`、`Version.h`、`Types.h`、`Error.h`、`ProviderConfig.h`、`Config.h`、`ToolPolicy.h`、`Tool.h`、`LlmProvider.h`、`Client.h`、`Session.h`、`Request.h`、`Axon.h`；每个公开头 Qt 模块 include ≤ 4。
- 每个公开头单独编译的 TU，只给 `Qt5::Core` 的 include 路径即可通过。
- 公开头中不得出现 `QtNetwork`、`QProcess`、`QThread`、`QThreadPool`、`QTimer`、`QEventLoop`、`QFile`、`QLoggingCategory` 字样。
- 公开头零内联实现（`Q_DECLARE_PRIVATE` 与端口纯虚析构除外，R-13）。

### 1.8 可执行守卫（阶段 2/3）

| 守卫 | 做法 | 失败即阻断 |
| --- | --- | --- |
| 公开头仅 QtCore | CMake 脚本扫描 `include/Axon/*.h` 的 `#include <Qt*`，只允许 `QtCore` | 是 |
| 公开头自包含 | 每个公开头单独作为 TU 编译（`check_header_self_contained`） | 是 |
| 公开头无实现细节类型 | 关键字扫描（见 1.7） | 是 |
| 核心域无 I/O | `src/core/**` 禁止出现 `QtNetwork`/`QProcess`/`QFile`/`QSettings` | 是 |
| 元类型注册 | 单元测试里用 `QSignalSpy` + 跨线程连接验证 `finished(Response)` 能送达 | 是 |
| 异常收口 | 人工评审 + 公共函数边界检查（01 E2） | 评审项 |

`HeaderHygiene` 编译目标（阶段 3，仅给 Qt5::Core 头路径）：

```cmake
# 工程最低 CMake 3.16（R-13）；本目标只给 Qt5::Core 头路径
add_library(AxonHeaderHygiene OBJECT tests/HeaderHygiene.cpp)
target_include_directories(AxonHeaderHygiene PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${Qt5Core_INCLUDE_DIRS})              # 故意不给 Qt5Network 的头路径
target_compile_features(AxonHeaderHygiene PRIVATE cxx_std_11)
```

```cpp
// tests/HeaderHygiene.cpp：只 include 13 个公开头，能编译即证明"公开头仅 QtCore"
#include <Axon/Export.h>
#include <Axon/Version.h>
#include <Axon/Types.h>
#include <Axon/Error.h>
#include <Axon/ProviderConfig.h>
#include <Axon/Config.h>
#include <Axon/ToolPolicy.h>
#include <Axon/Tool.h>
#include <Axon/LlmProvider.h>
#include <Axon/Client.h>
#include <Axon/Session.h>
#include <Axon/Request.h>
#include <Axon/Axon.h>
int main() { return 0; }
```

---

## 2. 事件模型：信号槽 vs 回调接口

### 2.1 取舍

| 维度 | `QObject` 信号槽（对应用） | 回调接口（对适配器） |
| --- | --- | --- |
| 学习成本 | Qt 使用方零成本，`connect` 即可 | 需要实现纯虚类、管理对象生命周期 |
| 生命周期 | 接收者是 `QObject` 时自动断连；`QPointer` 可观察 | 回调方自行保证，易悬空 |
| 线程 | 自动排队（`QueuedConnection`），发射线程即对象线程 | 需自行 `invokeMethod` |
| 可测性 | `QSignalSpy`/`QTRY_*` 直接验证 | 需要假实现记录调用 |
| 多播 | 天然支持多个接收者 | 需要自己维护列表 |
| 性能 | 每次发射有元对象开销（µs 级） | 直接虚调用（ns 级） |

**结论**：

- **应用侧（低侵入接入）只用信号槽**。这是 01 的决策（D7），本分册落实线程与顺序规则。
- **适配器侧（`LlmProvider`、`Tool`）用纯虚端口**：`LlmProvider` 通过 `ILlmSink` 回调把事件交给核心域；`Tool` 是同步端口，由执行器在工具线程调用、回到 Client 线程发信号。端口是"库调用实现者"的方向，不需要信号槽的多播与生命周期管理。
- **不提供 `IListener`/回调注册式公开 API**：非 `QObject` 使用方用 `connect(request, &Request::delta, context, lambda)` 即可覆盖；再加一层监听器接口是重复抽象（YAGNI，You Aren't Gonna Need It）。

### 2.2 公开信号清单（本分册权威）

`Request`（一轮请求回合；含工具执行与回填）：

| 中文名 | 信号签名 | 触发时机 | 次数 |
| --- | --- | --- | --- |
| 开始 | `void started();` | 请求已登记、provider 已受理；**经事件队列投递**（R-6），`send()` 栈内不发 | 每回合 1 次；工具回填后的后续往返**不重复发** |
| 增量 | `void delta(const QString &text);` | 合并后的正文增量（顺序保证、不丢字） | 0..N；非流式不发 |
| 工具调用 | `void toolCallStarted(const QString &callId, const QString &toolName);` | 通过校验与策略、即将提交执行 | 0..N；每个 `callId` 一次 |
| 工具结果 | `void toolCallFinished(const QString &callId, const axon::ToolResult &result, const axon::Error &error);` | 工具执行结束（成功/失败/取消） | 与 `toolCallStarted` 一一对应 |
| 工具确认 | `void toolApprovalRequested(const axon::ToolCallInfo &info);` | 策略要求宿主确认（只做展示，应答走 `ToolApprovalHandler`） | 0..N；每次待确认调用一次 |
| 完成 | `void finished(const axon::Response &response);` | 回合正常结束 | 终态，至多 1 次 |
| 错误 | `void failed(const axon::Error &error);` | 网络/协议/超时/内部错误终止回合；**不携带正文**（R-5） | 终态，至多 1 次 |
| 取消 | `void cancelled();` | 使用方 `cancel()` 且回合终止 | 终态，至多 1 次 |

`Request` 共 **8 个信号**（R-11）；`Client` 只有全局级信号：

| 中文名 | 信号签名 | 说明 |
| --- | --- | --- |
| 全局错误 | `void errorOccurred(const axon::Error &error);` | 只用于**全局级**错误（例如运行期 provider 不可用）；请求级错误一律走 `Request::failed`（01 E4） |

补充约定：

- 信号参数统一写 `const T &`（与 01 §7.3 一致）。
- `started()` 必须经事件队列投递（`invokeMethod`/`singleShot(0)`），不得在 `send()` 栈内同步发射；`send()` 返回后立即 `connect` 不会丢（R-6），A-01 用 `QSignalSpy` 可稳定断言。
- `toolApprovalRequested` **挂 `Request`**（不是 `Client`，R-11），只用于展示；应答走 `ToolApprovalHandler`（5.5）。
- `toolCallFinished` 中 `error.code == ErrorCode::NoError` 表示成功；失败时 `result` 为空、`error` 有值。**单个工具失败不自动终止回合**（是否终止由 03 的策略与 01 的回合语义决定）；只有回合级错误才 `failed`。
- 取消不是错误：`cancelled()` 不携带 `Error`；取消后**不再发射 `delta`**（待发增量丢弃；已发出的 `delta` 不可撤回，作为部分结果保留），也不会再有 `failed`/`finished`（01 §3.5、N-09 口径）。
- 流中断但已有增量时：已发的 `delta` 就是"部分结果"，`failed(Error)` **不带正文**、只补充错误信息；`StreamInterrupted` 的 message 提示"以 delta 为准"（R-5）。
- `started` 与终态之间的 `delta`/`toolCall*`/`toolApprovalRequested` 都保证在终态之前；终态之后库不再发射任何信号。

### 2.3 参数类型与所有权

| 规则 | 说明 |
| --- | --- |
| 只传值类型 | `QString`、`QByteArray`、`QJsonObject`、`Error`、`Response`、`ToolResult`、`ToolCall` 等；它们可拷贝、隐式共享 |
| 按 `const` 引用传 | 信号声明用 `const T &`；`QueuedConnection` 时 Qt 会拷贝到事件对象，隐式共享使拷贝廉价 |
| 不转移所有权 | 信号参数不 `new`、不 `delete`、不传 `QObject *`、不传内部指针（01 L5） |
| 不使用 `QSharedPointer` 作信号参数 | 生命周期语义复杂；需要共享就用值拷贝 |
| 大对象 | 全文在 `Response` 里（`QString` 隐式共享）；单参数超过 1 MiB 时由 02/03 的大小上限拦截 |
| 元类型 | 公开值类型 `Q_DECLARE_METATYPE` + `Client::create`/`createWithProvider` 内注册（1.6） |
| 出参 | 公开 API 不用"引用出参"；同步 API 返回 `bool` + `Error *`（如 `Client::create`/`createWithProvider`） |

### 2.4 终态唯一性

```mermaid
stateDiagram-v2
    state "已创建（Created）" as Created
    state "运行中（Running）" as Running
    state "取消中（Cancelling，内部）" as Cancelling
    state "已完成（Finished）" as Finished
    state "已失败（Failed）" as Failed
    state "已取消（Cancelled）" as Cancelled

    [*] --> Created
    Created --> Running: send() 登记；started 经队列投递
    Running --> Running: delta() / toolCallStarted() / toolCallFinished() / toolApprovalRequested()
    Running --> Cancelling: cancel()
    Running --> Finished: 正常结束 / finished(Response)
    Running --> Failed: 错误 / failed(Error)
    Cancelling --> Cancelled: provider 确认取消 / 兜底定时器到期
    Finished --> [*]
    Failed --> [*]
    Cancelled --> [*]
```

实现约束（缺一不可）：

1. **单一收口**：私有实现只暴露 `finishWithResponse` / `finishWithError` / `finishWithCancelled` 三个终态函数，内部统一检查 `m_terminalEmitted`，已终态则记 `[axon.request] 忽略重复终态` 警告并返回。
2. **状态先置、信号后发**：先置 `m_terminalEmitted = true` 与状态，再处理待发增量（`finished`/`failed` 冲刷；`cancelled` 丢弃，见 §4.4），最后发终态信号并 `deleteLater()`。这样终态信号槽里调用 `cancel()` 也不会再发 `cancelled`。
3. **迟到事件丢弃**：适配器在终态后仍可能投递 `onError`/`onFinished`（abort 的异步性）；核心域入口先检查状态，非 `Running` 直接丢弃。
4. **取消兜底**：`cancel()` 启动 `provider.cancelFallbackMs`（默认 30000 ms，范围 1000～300000，R-12）单次定时器；到期仍未收到 `onCancelled`，强制 `finishWithCancelled()` 并记 `[axon.request] 取消兜底超时，强制进入 Cancelled` 的 critical 日志。不复用 `streamIdleTimeoutMs`（适配器空闲超时）与 `requestTimeoutMs`（总时长）。
5. **终态后自动释放**：终态信号发射后调用 `deleteLater()`（01 D9）。使用方在终态前持裸指针，终态后应改用 `QPointer` 观察。

```cpp
// src/core/Request.cpp（RequestPrivate 的实现与公开类同 TU，示意）
void RequestPrivate::finishWithResponse(const Response &response)
{
    if (true == m_terminalEmitted) {                 // 终态唯一
        qCWarning(lcRequest) << "忽略重复终态";
        return;
    }
    m_terminalEmitted = true;                        // 先置位，防重入
    m_internalState = Request::State::Finished;
    flushDelta();                                    // 增量必须早于终态
    Q_Q(Request);
    emit q->finished(response);                      // 只在 Client 线程发射
    q->deleteLater();                                // 终态后自动释放
}
```

### 2.5 发射顺序与线程语义

- 所有公开信号都在 **Client 所属线程**发射；同线程连接默认直连（`Qt::AutoConnection` 解析为 `DirectConnection`），使用方不需要手动 `QueuedConnection`（01 §4.6）。
- **`send()` 栈内不发射任何公开信号**：`started` 经事件队列投递（R-6），因此"先 send 后 connect"与"先 connect 后 send"都能收到；`started` 仍早于 `delta` 与终态。
- 同线程直连：按 `emit` 顺序同步调用；跨线程队列：同一接收者按投递顺序先进先出（FIFO），Qt 保证同一线程事件队列有序。
- 多个接收者之间**不保证**跨对象顺序；不要依赖"A 的槽先于 B 的槽"。
- 库内禁止在别的线程直接 `emit` 公开信号：适配器事件先 `invokeMethod` 回 Client 线程（3.4），再由状态机发射。
- 发射期间不持有任何锁（库内无锁），避免槽内回调 `cancel()` 造成死锁。

### 2.6 禁止事项（使用方与库内共同遵守）

| 禁止 | 后果 | 正确做法 |
| --- | --- | --- |
| 在信号槽里直接 `delete` 发射者/接收者 | 发射栈悬空，崩溃 | `deleteLater()`；库在终态后自动 `deleteLater()` |
| 在槽里跑嵌套事件循环（`QEventLoop::exec`、`QDialog::exec`、`processEvents`） | 重入、终态重复、顺序错乱 | 槽里只做"记录 + 触发下一轮事件循环动作" |
| 在槽里阻塞等待（`waitForFinished`、`sleep`、同步 DNS） | UI 冻结、死锁 | 全异步；库不提供阻塞 API |
| 在槽里删除 `Client`/`Session`（发射者的祖先） | 正在发射的 `Request` 被连坐删除 | 先 `cancel()`，下一轮事件循环再 `deleteLater()` |
| 跨线程直接调用 `Client`/`Session`/`Request` 方法 | 线程亲和破坏，随机崩溃 | `QMetaObject::invokeMethod(client, lambda, Qt::QueuedConnection)` 回 Client 线程 |
| 在析构函数里 `emit` 业务信号 | 半析构对象、槽里访问已释放成员 | 析构路径静默取消，不发信号（3.6） |

---

## 3. 线程与事件循环

### 3.1 线程总览

```mermaid
flowchart TB
    subgraph T1["Client 所属线程（宿主线程，必须有事件循环）"]
        C["Client / Session / Request<br/>公开信号在此发射"]
        P["内置 LlmProvider 适配器"]
        N["QNetworkAccessManager<br/>（私有 .cpp）"]
        TM["超时 / 合并节流 QTimer"]
        E["工具执行器<br/>校验、策略、确认、调度"]
    end

    subgraph T2["工具线程池（每 Client 一个 QThreadPool）"]
        W1["工具线程 1<br/>Tool::execute（允许阻塞）"]
        W2["工具线程 2"]
    end

    subgraph T3["Qt 内部线程（不受库控制）"]
        DNS["DNS / 网络后端线程"]
    end

    UI["宿主 UI / 业务槽"]
    P --> N
    N --> DNS
    E -->|"QRunnable：参数副本 + 取消标志"| W1
    E --> W2
    W1 -.->|"invokeMethod 回投（context object）"| E
    C -.->|"信号：同线程直连"| UI
```

线程清单：

| 线程 | 谁创建 | 承载 | 规则 |
| --- | --- | --- | --- |
| Client 线程（宿主线程） | 使用方 | `Client`/`Session`/`Request`、provider、QNAM、定时器、工具调度 | 必须有事件循环；创建后不迁移（01 L1） |
| 工具线程池 | 库（每 Client 一个） | `Tool::execute`、`QFile`、`QProcess` | 无事件循环；允许阻塞；禁止碰 UI/QObject 父子 |
| Qt 内部线程 | Qt | DNS、网络后端 | 库不直接接触 |

### 3.2 唯一自管线程：工具线程池

- 每个 `Client` 持有自己的 `QThreadPool`（QtCore 自带，03 §7.1），`maxThreadCount = qMax(2, tools.maxParallelCalls)`。
- **惰性创建**：首次有工具调用时才 `new QThreadPool`，纯聊天应用不付线程代价。
- 并发顺序由执行器保证，不由线程池保证：`maxParallelCalls=1` 时同一轮 `tool_calls` 串行提交；同一工具实例不并发（03 §7.1）。
- 工具线程不跑事件循环：`QProcess` 用 `waitForReadyRead(100)` 轮询而非信号；`QFile` 分块读写并在块间检查取消标志（03 §7.2/§7.3）。
- 线程命名：runnable 首次运行时 `QThread::currentThread()->setObjectName("axon-tool")`，便于日志与调试。

**析构的有界等待**：

- `QThreadPool` 析构会等待所有 runnable 结束，无法配置为"不等待"。因此 Client 析构时：
  1. 置所有在途调用取消标志；
  2. `pool->clear()`（丢弃未开始任务）；
  3. `pool->waitForDone(kShutdownGraceMs)`，`kShutdownGraceMs = 2000`；
  4. 超时记 `[axon.client] 工具未响应取消，析构继续（Qt 将等待线程退出）` 的 critical 日志。
- 这是库内唯一的"受控阻塞"，只发生在析构路径；03 的契约要求工具在 100 ms 内响应取消，正常情况下远小于宽限期。
- 不在事件处理中途析构 `Client`（例如按钮槽里 `delete client`）：Example 演示在退出流程中析构。

### 3.3 QNetworkAccessManager 归属

| 问题 | 决策 |
| --- | --- |
| 谁拥有 QNAM | 内置 provider 适配器内部（`QtNetworkTransport`），**每 provider 实例一个**；provider 由 `Client` 的 pimpl 拥有 |
| 在哪个线程创建/使用/销毁 | Client 线程；QNAM 非线程安全，禁止跨线程访问 |
| 何时创建 | 惰性：首次 `sendChat` 前创建；创建前检查 `QCoreApplication::instance() != nullptr`，否则 `Error{ConfigInvalid}` |
| 销毁顺序 | 先取消所有在途请求并 `abort`，再销毁 provider（含 QNAM）；必须在 `QCoreApplication` 销毁前完成 |
| 连接复用 | 同一 Client 的多个请求共享 QNAM 的连接池；不使用磁盘缓存 |
| 线程迁移 | 不支持 `moveToThread`；`Client` 记录创建线程，公开方法入口校验 |

- QNAM 的 `finished(QNetworkReply*)`、`readyRead`、`errorOccurred`（Qt 5.15+）/`error`（Qt 5.12）都在 Client 线程触发；适配器在回调里只做"缓冲 + 分帧 + 解析 + 队列投递"，不做业务回调。
- 不把 QNAM 放到 worker 线程：QNAM 本身异步，多一个线程只增加亲和错误面（见 9.2 被否决方案）。
- 自定义 `LlmProvider` 若用别的技术栈，也必须满足：事件异步、队列投递到 Client 线程、终态唯一、错误用 `Error` 表达（02 §2.4）；通过 `Client::createWithProvider` 注入（R-14/MIN-04）。

### 3.4 跨线程投递规则

统一使用 **context object 模式**（Qt 5.10+，5.12 可用）：

```cpp
// 适配器线程 → Client 线程：sink 是 context object
QMetaObject::invokeMethod(pSink, [pSink, text]() {
    pSink->onContentDelta(text);          // 在 Client 线程执行
}, Qt::QueuedConnection);
```

```cpp
// 工具线程 → Client 线程：执行器对象是 context object
QMetaObject::invokeMethod(pExecutor, [pExecutor, outcome]() {
    pExecutor->onToolFinished(outcome);   // 在 Client 线程执行
}, Qt::QueuedConnection);
```

规则：

1. **即使同线程也排队**（02 §2.1 第 5 条）：避免在 `readyRead`/工具线程返回的栈帧里重入业务代码。用户在增量槽里调用 `cancel()` 时，取消动作发生在干净的事件循环轮次，而不是网络回调栈帧；`started` 同样走队列投递（R-6）。
2. **context object 必须是接收事件的 QObject**：它先于事件析构时，未投递事件被 Qt 自动丢弃，不会回调野指针（这是 `ILlmSink` 继承 `QObject` 的唯一理由）。
3. **不使用字符串版 `invokeMethod`**（`"onDelta"` + `Q_ARG`）：拼错只在运行期发现，重构不友好。
4. **不使用 `QPointer` 作为主要守卫**：`QPointer` 的跨线程读有争议；context object 由 Qt 保证丢弃语义。`QPointer` 只用于"观察对象是否已删除"的辅助判断。
5. **参数只传值**：`QString`/`Error`/`Response`/工具结果全部拷贝进 lambda；lambda 不捕获 `this`（捕获 context object 指针本身即可，且 context 存活由 Qt 保证）。
6. **不跨线程 emit 公开信号**：信号只在 Client 线程发射（3.3/2.5）。
7. **禁止 `Qt::BlockingQueuedConnection`**：会阻塞调用线程，违反 Q5。测试代码例外（8.2）。

### 3.5 取消顺序

```mermaid
sequenceDiagram
    autonumber
    participant U as 使用方（Client 线程）
    participant RQ as Request
    participant SE as Session / 核心域
    participant PR as LlmProvider 适配器
    participant NET as QNAM（Client 线程）

    U->>RQ: cancel()
    RQ->>RQ: 状态 Running → Cancelling（同步、幂等）
    RQ->>SE: 取消在途工具（置协作式取消标志）
    RQ->>PR: cancel(requestId)（同步返回，不等待）
    PR->>NET: abort()（异步释放连接）
    RQ->>RQ: 启动兜底定时器 provider.cancelFallbackMs（默认 30000 ms）
    NET-->>PR: finished(OperationCanceledError)（迟到，被忽略）
    PR-)RQ: 队列投递 onCancelled
    RQ->>RQ: Cancelling → Cancelled
    RQ->>RQ: 丢弃待发增量（取消后不再发 delta）
    RQ-->>U: emit cancelled()
    RQ->>RQ: deleteLater()

    alt 兜底定时器先到
        RQ->>RQ: 强制 Cancelled + critical 日志
        RQ-->>U: emit cancelled()
    end
```

要点：

- `cancel()` 同步返回，只做"置位 + 通知 + 启动兜底"；真正的 `abort` 与终态由事件循环异步完成。
- 取消后**不再发射 `delta`**：已缓冲待发的增量直接丢弃；已发出的 `delta` 不可撤回（作为部分结果保留）。随后才是 `cancelled()`，不会再收到 `finished`/`failed`。
- `cancel()` 幂等：`Cancelling` 或终态时再次调用直接返回。
- 取消**不产生**工具 `tool` 消息（03 §7.6）；未开始的工具调用直接回填 `ToolCancelled`（不经过 `toolCallStarted`，03 §7.4 约定）。

### 3.6 析构顺序（确定性拆除）

```mermaid
sequenceDiagram
    autonumber
    participant U as 使用方
    participant CL as Client
    participant SE as Session
    participant RQ as Request
    participant PR as Provider
    participant POOL as 工具线程池
    participant NET as QNAM

    U->>CL: delete client（或父对象析构）
    CL->>CL: shutdown()：标记关闭，拒绝新请求
    CL->>SE: 在 d_ptr 销毁前，逐个 delete session
    SE->>RQ: 逐个 delete request（静默取消，不 emit）
    SE->>PR: cancel 在途请求
    CL->>POOL: clear() + waitForDone(2000ms)
    CL->>PR: delete provider
    PR->>NET: abort + delete QNAM（Client 线程）
    CL->>CL: 销毁 d_ptr（定时器、状态）
    Note over CL: 之后 ~QObject 收尾，已无子对象
```

铁律：

1. **父对象在自身 `d_ptr` 销毁前显式删除子对象**：`Session` 的 `d_ptr` 可能持有 `Client` 私有实现的指针；若依赖 `~QObject` 在 `d_ptr` 之后删子对象，子对象析构会访问已释放的父实现。显式删除是唯一安全的确定性顺序。
2. **析构路径静默取消**：不 `emit` 任何信号（半析构对象 + 用户槽可能重入）。使用方若需要"被取消"通知，应在删除前显式 `cancel()` 并等终态；`QObject::destroyed` 可作为兜底观察。
3. **`Request` 正常终态后 `deleteLater()`**：若父对象先被删，子对象随父删除，`deleteLater` 事件被 Qt 丢弃，安全。
4. **provider 生命周期**：内置 provider 由 `Client` 拥有；自定义 provider 由使用方拥有且必须活过 `Client`（01 §3.2）。
5. **`QCoreApplication` 之后不碰网络对象**：使用方必须在应用退出前销毁 `Client`；Example 的组合根负责这一点。
6. **不等待网络**：析构只 `abort`，不 `waitForFinished`；QNAM 在 Client 线程销毁时自行清理。

### 3.7 禁止阻塞调用清单

| 禁止 | 替代 |
| --- | --- |
| `QNetworkReply::waitForReadyRead`/`waitForFinished` | 信号 + 事件循环 |
| `QProcess::waitForFinished(-1)` 在 Client 线程 | 工具线程内用有界轮询（`waitForReadyRead(100)` + 取消标志 + 超时） |
| `QThread::wait`/`sleep`/`msleep`/`usleep` | 定时器 + 事件循环 |
| `QEventLoop` 嵌套、`QCoreApplication::processEvents` | 禁止；拆成事件循环轮次 |
| 同步 DNS（`QHostInfo::fromName`） | 交给 QNAM；或 `QHostInfo::lookupHost` 异步 |
| `QMutex`/`QSemaphore` 阻塞等待 | 不用；状态只在一个线程变更，跨线程只传值/原子标志 |
| `QThreadPool::waitForDone()` 无上限 | 只在析构用有界版本（3.2） |
| 忙等 `while (!done) {}` | 信号/定时器 |
| 库内安装 `qInstallMessageHandler` | 不安装；用 `QLoggingCategory` 规则与 `Config.logging.level` 过滤 |

### 3.8 亲和自检与事件循环检测

- `Client` 在构造时记录 `QThread::currentThread()` 为 `m_ownerThread`；每个公开方法入口执行：

```cpp
// src/internal/ThreadCheck.h（私有头，R-13）
#define AXON_ASSERT_CLIENT_THREAD(d)                                            \
    do {                                                                        \
        if (QThread::currentThread() != (d)->ownerThread()) {                   \
            qCCritical(lcClient) << "跨线程调用 Client API，已拒绝";            \
            Q_ASSERT_X(false, "axon", "Client API 只能在所属线程调用");         \
            return;                                                             \
        }                                                                       \
    } while (false)
```

- Debug 构建：`Q_ASSERT` 直接暴露误用；Release 构建：记 critical 日志并返回（不静默、不排队）。
- 事件循环检测：`QAbstractEventDispatcher::instance(QThread::currentThread()) != nullptr`；不存在时 `Client::create`/`Client::createWithProvider` 返回 `nullptr` + `Error{ConfigInvalid, "创建 Client 的线程没有事件循环"}`。
- **工具/配置类公开方法同样只在 Client 线程**（R-7）：`registerTool`/`unregisterTool`/`setToolEnabled`/`availableTools`/`isToolBusy`/`setApiKey`/`setToolApprovalHandler` 与 `Session`/`Request` 方法一致；跨线程 = 误用，Debug 断言、Release 返回 `false`（查询类返回空）并记 warning，错误码统一 `ConfigInvalid`，不静默排队。
- `moveToThread` 不支持（01 L1）：公开方法用 `ownerThread` 比对可捕获迁移后的误用；文档明确写"不要移动 Client/Session/Request"。

---

## 4. 流式处理

### 4.1 分片 → 解析 → 信号链路

```mermaid
flowchart LR
    A["QNetworkReply::readyRead<br/>（任意字节边界）"] --> B["字节缓冲<br/>追加 readAll()"]
    B --> C["SSE 分帧器<br/>按空行切事件"]
    C --> D["data: 行 → JSON 解析"]
    D --> E["增量提取<br/>content / reasoning_content / tool_calls 分片"]
    E --> F["invokeMethod 队列投递<br/>（context = ILlmSink）"]
    F --> G["核心域状态机<br/>追加合并缓冲"]
    G --> H{"16 ms 定时器<br/>或 ≥ 8 KiB"}
    H -->|"到点"| I["emit delta(合并文本)"]
    D --> J["data: [DONE]<br/>或 finish_reason"]
    J --> K["终态收口<br/>flush → finished"]
```

> `ChatRequest.stream`（R-2）决定走 SSE 还是一次性 JSON：`true` 走上图；`false` 时适配器只解析一次，并在内部合成一次 `onContentDelta(全文)`（核心域只累加、不 emit 公开 `delta`，见 4.6）。

```mermaid
sequenceDiagram
    autonumber
    participant U as 使用方（Client 线程）
    participant RQ as Request
    participant PR as Provider 适配器
    participant NET as QNAM / QNetworkReply
    participant S as 服务端

    U->>RQ: session->send(...)
    RQ->>PR: sendChat(chatRequest, sink)
    RQ-)U: started()（队列投递；send 返回后、首帧前）
    PR->>NET: POST /chat/completions（stream=true）
    NET->>S: HTTP 请求
    S-->>NET: 200 + text/event-stream
    loop 每个网络分片
        NET-->>PR: readyRead
        PR->>PR: 追加缓冲 + SSE 分帧 + JSON → 事件
        PR-)RQ: 队列投递 onContentDelta（context = sink）
        RQ->>RQ: 追加合并缓冲，启动 16 ms 定时器
        RQ-->>U: delta(合并后的文本)
    end
    S-->>NET: data: [DONE]
    PR-)RQ: 队列投递 onFinished(finishReason, usage)
    RQ->>RQ: 强制冲刷合并缓冲
    RQ-->>U: delta(最后一段，如有)
    RQ-->>U: finished(Response)
    RQ->>RQ: deleteLater()
```

> `send()` 栈内不发射任何公开信号（R-6）：上图 `started` 用队列箭头，表示"`send()` 已返回、事件循环下一轮才到达"，因此"send 后立即 connect"不会丢。

### 4.2 分帧与 UTF-8 边界

- **按字节缓冲、按空行切事件**：SSE 事件以 `\n\n` 分隔（兼容 `\r\n\r\n`）；一个事件可能跨多个 TCP 分片，一个分片也可能含多个事件。
- **不按 UTF-8 字符切分**：缓冲是 `QByteArray`，只有完整 JSON 才 `QString::fromUtf8`；避免半个汉字被截断产生替换字符。
- 处理 `data:` 多行拼接（SSE 规范）；忽略 `:` 注释行（`: keep-alive`）但**空闲超时计时器要重置**（02 §7.3：任意字节到达即重置）。
- `data: [DONE]` 结束流；空行结束当前事件；连续空行不产生空 `delta`（02 P-05）。
- 单帧解析失败：记 warning 跳过（02 §7.2 第 4 条：一帧坏不杀流）；连续 3 帧失败 → `ParseError` 终态。
- 缓冲上限（R-4）：**单层 1 MiB**——未分帧的累计缓冲与单个事件都不得超过 1 MiB（超限 → `ParseError` 并 abort）。不设第二层更小的上限，避免测试断言含糊。

### 4.3 合并/节流与背压

**逐 token 发信号的代价**（量化）：

| 成本项 | 量级 | 说明 |
| --- | --- | --- |
| 一次同线程 `emit` | 1–3 µs | 元对象调用 + 槽执行，CPU 不是瓶颈 |
| 一次跨线程队列投递 | 一次 `malloc` + 事件投递 | 约数 µs；DeepSeek 输出 30–60 token/s，合计可忽略 |
| 接收端 UI 追加 + 重排 | **O(n²)** 总成本 | 每 token 追加 `QTextEdit`/`QPlainTextEdit` 触发重排；8k 字回答下可达数百万次布局操作，这是真正的代价 |
| 事件队列长度 | 与 token 数线性 | 消费端慢时堆积；Qt 网络无 pushback |

**策略**（核心域实现，`RequestPrivate`）：

| 参数 | 值 | 说明 |
| --- | --- | --- |
| 合并窗口 | 16 ms（≈60 Hz） | 单次定时器；首个增量到达时启动 |
| 强制冲刷阈值 | 8 KiB | 单帧可能很大；超阈值立即冲刷，避免延迟与内存峰值 |
| 配置开关 | 暂不开放 | YAGNI；若 UI 需要更低延迟，阶段 4 再评估（先量测） |
| 终态前 | `finished`/`failed` 强制冲刷；`cancelled` 丢弃待发 | 保证已发 `delta` 早于终态；取消后不再有 `delta`（N-09） |

**背压（backpressure）边界**：

- Qt 网络层没有"暂停读取"的公开 API；库不主动限流。合并只降低**信号频率**，不降低网络读取速度。
- 真正的背压靠使用方：UI 槽只做"追加到自有缓冲 + 请求重绘"，重绘本身用 `QTimer` 合并；不要在 `delta` 槽里做同步布局/文件写入。
- 事件队列堆积的兜底是 02 的流上限与 01 的总超时；库不提供丢弃策略（丢弃会造成文本缺失，语义更糟）。

```cpp
// src/core/Request.cpp（RequestPrivate 的实现与公开类同 TU，示意）
void RequestPrivate::appendDelta(const QString &text)
{
    if (Request::State::Running != m_internalState) {   // 终态/取消后丢弃迟到增量
        return;
    }
    if (true == text.isEmpty()) {
        return;                                // 空串不发（02 事件契约）
    }
    m_pendingDelta += text;
    if (m_pendingDelta.size() >= kMaxPendingDeltaChars) {
        flushDelta();                          // 超过 8 KiB 立即冲刷
        return;
    }
    if (false == m_flushTimer.isActive()) {
        m_flushTimer.start(kFlushIntervalMs);  // 16 ms 单次
    }
}

void RequestPrivate::flushDelta()
{
    if (true == m_pendingDelta.isEmpty()) {
        return;
    }
    // 先取副本再清空：槽内若重入/调用 cancel，也不会重复发射同一段
    const QString text = m_pendingDelta;
    m_pendingDelta.clear();
    m_flushTimer.stop();

    Q_Q(Request);
    emit q->delta(text);                       // 只在 Client 线程发射
    // 槽内可能 deleteLater()；此后只检查状态，不再假设对象存活
}
```

### 4.4 终态前 flush 与顺序

- `finishWithResponse`/`finishWithError` 先 `flushDelta()` 再发终态；`finishWithCancelled` **丢弃**待发增量（取消后不再发 `delta`，N-09）再发 `cancelled()`；已发出的 `delta` 不可撤回。
- 工具调用分片聚合完成时也先 `flushDelta()` 再发 `toolCallStarted`，保证用户先看到已生成文本。
- 保证不变量：**所有 `delta` 拼接结果 == `finished(Response)` 的正文**（字段名以 01 为准；同一缓冲来源，不做二次拼接）；`failed` 时已发 `delta` 即部分结果，`failed(Error)` **不携带正文**（R-5）。
- `started()` 最先（队列投递，但顺序上早于所有 `delta`）；`toolCall*`/`toolApprovalRequested` 与 `delta` 的相对顺序按解析/策略到达顺序；终态在最后。

### 4.5 UI 重入风险

| 风险 | 场景 | 防护 |
| --- | --- | --- |
| 槽内 `processEvents`/嵌套事件循环 | 增量槽里跑模态框 | 文档禁止；库侧状态机挡重复终态，但顺序无法保证 |
| 槽内 `cancel()` | 用户点"停止" | 取消在干净事件循环轮次执行（3.4）；`delta` 发射后只检查状态 |
| 槽内直接 `delete request` | 想"用完就删" | 禁止；用 `deleteLater`（库终态后已自动删） |
| 槽内删除 `Session`/`Client` | 关闭窗口时清理 | 先 `cancel` 等终态，下一轮再删；或在退出流程统一销毁 |
| 槽内再次 `send` | 自动续写 | 允许；产生新的 `Request`，各自独立状态机 |
| 槽内同步 IO/阻塞等待 | 顺手写文件 | 禁止；转线程池或工具 |

```cpp
// 正确写法（示意）：send 后立即 connect 也可，started 经队列投递不会丢（R-6）
axon::Request *request = session->send(ChatMessage::user("你好"));
connect(request, &axon::Request::delta, this, [this](const QString &text) {
    m_textBuffer += text;            // 只累积，不做布局
    scheduleRepaint();               // 用 16 ms 定时器合并重绘
});
connect(request, &axon::Request::cancelled, this, [this]() {
    m_stopButton->setEnabled(false); // 终态后 Request 会自动 deleteLater
});
```

### 4.6 非流式同源（R-2/MIN-09）

- `ChatRequest.stream`（由 `RequestOptions.stream` 赋值）是唯一分流点：`true` 发 SSE；`false` 发普通 JSON、适配器只解析一次。
- **非流式时适配器内部仍合成一次 `onContentDelta(全文)`**，保证解析与终态路径同源；核心域只把它累加进 `Response`，**不 emit 公开 `delta`**（与 01 A2、主文档 §7.1 一致）。
- 使用方看到的非流式序列：`started()` → `finished(Response)`（或 `failed`/`cancelled`），全文在 `Response`。
- 服务端把流式请求降级为 `application/json` 时（02 P-12），适配器按非流式路径合成一次增量 + `finished`，核心域无感知。

---

## 5. 工具执行

### 5.1 执行模型

```mermaid
sequenceDiagram
    autonumber
    participant RQ as Request（Client 线程）
    participant EX as 工具执行器（Client 线程）
    participant POOL as 工具线程池
    participant TOOL as 工具实现
    participant H as 宿主 ToolApprovalHandler
    participant PR as Provider 适配器

    RQ->>EX: 提交 tool_calls（已聚合）
    EX->>EX: 参数校验 → 策略判定
    opt 策略要求宿主确认
        EX->>RQ: emit toolApprovalRequested(info)（只展示）
        EX->>H: requestApproval(info, reply)（reply 由库创建并持有）
        H-->>EX: complete(true/false)（只生效一次，可从任意线程）
        Note over EX: 完成/超时/取消后由库 deleteLater(reply)
    end
    EX->>RQ: emit toolCallStarted(callId, toolName)
    EX->>POOL: start(QRunnable：参数副本 + ToolContext)
    POOL->>TOOL: execute(arguments, context, &result, &error)
    Note over TOOL: 允许阻塞；<br/>块间/循环中检查取消标志
    TOOL-->>POOL: 返回（true=成功 / false=失败）
    POOL-)EX: invokeMethod 回投（context = 执行器）
    EX->>RQ: emit toolCallFinished(callId, result, error)
    RQ->>PR: 组装 tool 消息，发起下一轮（若未超轮次）
```

约定：

- `Tool::execute` 是**同步端口**（03 §3.1）：工具线程内允许阻塞；完成回调由执行器在 Client 线程发出，工具不参与事件投递。
- 每个 `toolCallStarted` 必有一个 `toolCallFinished`；被校验/策略拦下的调用**不发** `Started`，直接回填错误（03 §7.4、R-11）。
- 同一工具实例不并发；同一轮默认串行（`maxParallelCalls=1`）；回填顺序 = 模型返回顺序（03 §7.5）。
- 工具执行时间计入 `requestTimeoutMs`（总时长，默认 0 = 关闭，01 §3.5）；工具自身超时（shell 30 s，03 §5.4.2）先到者生效。

### 5.2 工具线程与 QProcess

- `QProcess` 在**使用它的工具线程**创建、使用、销毁（QProcess 必须在同线程）；工具线程没有事件循环，因此**不用信号**，用有界轮询。
- 等待循环（03 §5.4.3）：
  1. `start()` 后轮询 `waitForStarted`/`waitForReadyRead(100)`；
  2. 每轮排空 stdout/stderr（避免子进程写满管道缓冲区死锁，QProcess 经典坑）；
  3. 每轮检查取消标志与 `QElapsedTimer` 超时；
  4. 超时/取消：先 `terminate()`，宽限后杀进程树（Windows `taskkill /T /F`；Unix 杀进程组，03 §5.4.2）；
  5. 收尾用有界 `waitForFinished(100)` 轮询，不无限等待。
- 输出上限（03）：达到上限后标记截断，但**继续排空管道**直到进程退出，防止死锁。
- 退出判定：`exitStatus == NormalExit && exitCode == 0` 为成功（细节由 03 定）；非零退出映射 `ToolExecutionFailed`，超时映射 `ToolTimeout`，取消映射 `ToolCancelled`。

> 与任务措辞的对齐：从 Client 线程视角，工具执行是**完全异步**的（提交即返回，完成走队列投递）；"QProcess 异步"指"调用方线程不被阻塞、进程输出经事件循环回投"，而不是"QProcess 在 Client 线程用信号驱动"。工具线程不是 GUI 线程，允许阻塞轮询；这样既满足"GUI 线程永不阻塞"，又与 03 的同步端口一致。

### 5.3 文件 IO

- 所有工具文件读写都在工具线程：`QFile`/`QSaveFile` 在 worker 中创建、使用、销毁（实例级非线程安全）。
- 按块读写（64 KiB/块），块间检查取消标志（03 §7.2）；大小上限（03）在执行前拦截，超限不进线程池。
- 核心域零文件 IO（01 §5.5）：配置读取、密钥加载都在 example 侧。
- 不需要额外异步 IO 抽象：Qt5 没有异步 `QFile`，`QtConcurrent` 是额外模块（被否决，9.2）。

### 5.4 取消与超时

```mermaid
sequenceDiagram
    autonumber
    participant RQ as Request
    participant EX as 工具执行器
    participant W as 工具线程
    participant P as QProcess

    RQ->>EX: Request::cancel() / Session::cancelAll()（整轮取消）
    EX->>EX: 未开始调用：直接回填 ToolCancelled
    EX->>W: 在途调用：置协作式取消标志
    W->>P: 轮询发现取消 → terminate()
    alt 宽限期内退出
        P-->>W: finished（非零/被终止）
    else 宽限期到
        W->>P: 杀进程树（taskkill /T /F 或 kill 进程组）
        P-->>W: finished
    end
    W-->>EX: 返回 ToolCancelled
    EX->>RQ: 队列投递 toolCallFinished（error=ToolCancelled）
```

- 取消是**协作式**的：工具在长循环/块边界轮询 `ToolContext::isCancellationRequested()`；库不强杀工具线程（强杀破坏 Qt 对象与堆状态）。
- `ToolContext` 的取消标志用 `QAtomicInt`（原子读，跨线程安全）；其余字段（`workspaceRoot`/`callId`/`requestId`）在创建后只读，不跨线程修改。
- 超时：shell 默认 30 s、硬上限 10 min（03）；文件工具靠大小上限；`requestTimeoutMs` 覆盖整轮（含工具，默认 0 = 关闭）。
- 取消整轮时**不产生** `tool` 消息（03 §7.6）；未开始调用直接回填 `ToolCancelled`。

### 5.5 宿主确认（异步，R-10）

- 需要宿主确认的危险命令：确认在 **Client 线程**、提交工具线程**之前**完成（03 §5.5.2），因此不占工具线程、不阻塞事件循环。
- handler 通过 `Client::setToolApprovalHandler()` 注册；该调用与其它工具/配置方法一样**仅限 Client 线程**（R-7）。
- 公开接口（`Axon/Tool.h`）：`ToolApprovalHandler::requestApproval(const ToolCallInfo &call, ToolApprovalReply *reply)`；**没有 `std::function`**（避免 ABI 与生命周期问题）。
- **所有权**：`ToolApprovalReply` 由**库创建并持有**，只把裸指针借给 handler；handler **不得 delete、不得保存裸指针跨请求**。
- **应答**：`ToolApprovalReply::complete(bool approved)` 只接受一次（原子置位，重复调用忽略并记 warning），可从任意线程调用（实现内部 `invokeMethod` 回投 Client 线程）。
- **释放**：库在"应答完成 / 超过 `policy.confirmationTimeoutMs`（默认 30 s）/ 请求被取消"三种情况下 `deleteLater()` 释放 reply；超时后迟到的 `complete` 丢弃。
- **展示事件**：`Request::toolApprovalRequested(const ToolCallInfo &)`（R-11）只用于展示，不承载应答；未注册 handler 而策略要求确认时按拒绝处理（fail-closed）。
- **超时**：命中 `ToolConfirmationTimeout`；拒绝命中 `ToolConfirmationDenied`；两者都不执行工具。

### 5.6 禁止 GUI 线程阻塞 IO

| 操作 | 执行位置 | 说明 |
| --- | --- | --- |
| 网络请求/流式读取 | Client 线程（异步） | QNAM 事件驱动，不阻塞 |
| SSE 分帧/JSON 解析 | Client 线程（同步纯函数） | 每帧微秒级；不写文件、不弹窗 |
| 工具文件读写 | 工具线程 | 分块 + 取消检查 |
| Shell 执行 | 工具线程（QProcess 轮询） | 进程树终止 + 超时 |
| 工具参数校验/策略/确认 | Client 线程 | 纯内存 + 异步确认，不阻塞 |
| 配置读取/密钥来源 | example（应用侧） | 库不读文件（01 §3.3） |
| 日志 | 调用线程（`QLoggingCategory`） | 量小；禁止热路径大日志、禁止打印密钥/正文 |

---

## 6. 生命周期与错误处理

### 6.1 pimpl 析构与父子关系

- `Client`/`Session`/`Request`/`ToolContext` 走 pimpl；`ToolRegistry` 是**内部类**（`src/core/private/ToolRegistry.h`），不进公开头；端口（`LlmProvider`/`Tool`）是纯虚接口，不用 pimpl，且**允许内联纯虚析构**（R-13/MIN-11）。
- 公开类析构在 `.cpp` 定义（1.5 P1）；析构中不 `emit` 业务信号（3.6）。
- 父子关系：`Session` 默认父 `Client`；`Request` 默认父 `Session`；`Client` 父为使用方传入的 `parent`（可为 `nullptr`）。
- 确定性拆除：父对象在 `d_ptr` 销毁前显式删除子对象（3.6 铁律 1），不依赖 `~QObject` 的子对象删除顺序。
- 工具对象**不被库拥有**（03 §3.1.3）：注销后不再分发新调用，但不等待在途调用；使用方必须保证工具活过在途调用。
- 自定义 provider 由使用方拥有且必须活过 `Client`（01 §3.2），通过 `Client::createWithProvider` 注入。

### 6.2 异常策略（Qt5 风格，异常不穿透）

- 核心域不抛异常、不用异常做控制流；错误一律 `Error` 值对象（01 E1）。
- 公共边界收口（01 E2）：**有 Request 可承载终态的入口**（`Request` 内部路径、provider/tool 回调路径）用 `try/catch(...)` 收口为 `failed(Error{InternalError})`；**无 Request 的入口**（`Client::create`/`createWithProvider` 返回 `nullptr` + `Error` 出参；`Session::send` 返回 `nullptr` + 中文 warning；`Session` 的查询/追加返回默认值 + 中文 warning）**不抛异常**；工具边界兜底为 `ToolExecutionFailed`（03 §3.1.4）。
- **v1 明确要求启用异常（Qt 默认配置），不支持 `QT_NO_EXCEPTIONS` 构建**：全仓 `catch` 未加条件编译守卫，若宿主以 `QT_NO_EXCEPTIONS` 构建，库**不承诺可用**；后续可选：统一 `AXON_TRY`/`AXON_CATCH` 宏（本期不做）。
- 公开 API 不声明 `noexcept`（保持 Qt5 风格与 ABI 简单）。
- 用户槽内抛异常会穿透 Qt 事件循环（Qt 文档视为未定义行为）；文档明确要求槽内不得抛异常，库不捕获用户槽异常（那是使用方边界）。
- `bad_alloc` 不特殊处理（与 Qt 一致）。

### 6.3 错误模型与终态映射

错误码定义以 01 §3.4 为准（01 统一分配，02/03 只补枚举项；主文档 R 表已裁决旧名）。终态映射：

| 事件 | 终态信号 | 说明 |
| --- | --- | --- |
| provider `onFinished` | `finished(Response)` | 正常结束；`finish_reason` 异常（content_filter 等）由 02 映射为 `failed(AbnormalFinish)` |
| provider `onError` | `failed(Error)` | 网络/HTTP/协议/解析错误；**不携带正文**（R-5） |
| 连接超时 | `failed(Error{Timeout, detail="connect"})` | 适配器计时（02 §7.3） |
| 空闲超时 | `failed(Error{Timeout, detail="idle"})` | 适配器计时，默认 `streamIdleTimeoutMs=120000` |
| 总时长超时 | `failed(Error{Timeout, detail="total"})` | 核心域计时，`requestTimeoutMs` 默认 0（关闭），覆盖工具循环（01 §3.5） |
| `cancel()` 确认 | `cancelled()` | 不携带 `Error`（取消不是错误，01 E6） |
| 取消兜底到期 | `cancelled()` + critical 日志 | 时基 `provider.cancelFallbackMs`（默认 30000 ms，R-12） |
| 空密钥首次请求前 | `failed(Error{ConfigMissingApiKey})` | 本地拦截、不发请求（R-3） |
| 工具确认超时/拒绝 | `toolCallFinished` 带 `ToolConfirmationTimeout`/`ToolConfirmationDenied` | 不执行工具（5.5） |
| 工具失败/取消 | `toolCallFinished` 带 `Error` | 单工具失败不自动终止回合；是否终止由 03/01 策略决定 |
| 线程误用 | 同步返回 `false`/空 + warning（不产生终态） | 错误码 `ConfigInvalid`（R-7） |
| 内部异常 | 有 Request 可承载终态 → `failed(Error{InternalError})`；无 Request 的入口 → `nullptr`/默认值 + 中文 warning（不产生终态） | 公共边界收口（6.2） |

### 6.4 日志

- 分类（`QLoggingCategory`，仅内部）：`axon.client`、`axon.request`、`axon.stream`、`axon.provider`、`axon.tool`、`axon.net`。
- 格式遵循 cpp-qt-style：`[模块标识] 中文描述`，例如 `[axon.stream] SSE 分帧失败，已连续 3 帧（code=ParseError）`；允许保留必要英文术语/错误码。
- 级别：`qCDebug` 帧级（默认关）、`qCInfo` 状态变化、`qCWarning` 可恢复异常、`qCCritical` 不可恢复。
- **禁止 silent fail**：每个错误分支至少一条日志或一个 `Error` 终态。
- 脱敏：不打印 `Authorization`/`apiKey`；URL 只打印 `scheme://host/path`；响应正文默认不打印（debug 级只打印长度与截断片段，需显式开启规则）。
- **不安装全局消息处理器**：日志由宿主已有 handler 输出；`Config.logging.level` 由库内 `src/internal/AxonLog.h` 封装按阈值过滤（不修改全局 `QT_LOGGING_RULES`）。
- 线程名：工具线程 `axon-tool`；便于日志中区分。

### 6.5 线程命名与诊断

| 项 | 做法 |
| --- | --- |
| 工具线程名 | runnable 首次运行 `QThread::currentThread()->setObjectName("axon-tool")` |
| Client 线程 | 宿主命名，库不改 |
| 诊断钩子 | 依赖 `QLoggingCategory` 规则（`QT_LOGGING_RULES="axon.*.debug=true"`）；不新增自定义开关（YAGNI） |
| 版本 | `AXON_VERSION` + `axon::version()`（01 §5.4） |

---

## 7. Qt 5.12 / C++11 兼容陷阱

### 7.1 信号与重载

| 陷阱 | 说明 | 对策 |
| --- | --- | --- |
| `QNetworkReply::error` vs `errorOccurred` | Qt 5.15 把 `error(QNetworkReply::NetworkError)` 标记弃用，新增 `errorOccurred` | 版本宏封装（见下）；5.12 用 `QOverload` |
| `QProcess::finished` 重载 | 有 `finished(int)`（弃用）与 `finished(int, QProcess::ExitStatus)` | `QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished)` |
| `QProcess::errorOccurred` | Qt 5.6+ 才有；5.12 可用 | 直接用 |
| `QAbstractSocket::error` | 5.15 同样改名 `errorOccurred` | 适配器内部按版本宏处理 |
| `QOverload` | Qt 5.7+；5.12 可用 | 直接用，不用 `static_cast` 手工消歧 |

```cpp
// src/adapter/net/QtNetworkTransport.cpp（私有，示意）
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    connect(pReply, &QNetworkReply::errorOccurred,
            this, &QtNetworkTransport::onReplyError);
#else
    connect(pReply, QOverload<QNetworkReply::NetworkError>::of(&QNetworkReply::error),
            this, &QtNetworkTransport::onReplyError);
#endif

connect(pProcess, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished),
        this, &ShellExecTool::onProcessFinished);
```

### 7.2 元类型与 moc

| 陷阱 | 说明 | 对策 |
| --- | --- | --- |
| 跨线程信号丢事件 | 值类型未注册 → "Cannot queue arguments" | 值类型头 `Q_DECLARE_METATYPE`（`Error`/`Response`/`ToolResult`/`ToolCallInfo`）；`Client::create`/`createWithProvider` 内 `qRegisterMetaType`（1.6） |
| `Q_DECLARE_METATYPE` 位置 | 必须在命名空间外、类型定义之后 | 放在值类型头末尾 |
| moc 只扫公开头 | 私有类不加 `Q_OBJECT`；若必须，`.cpp` 末尾 `#include "Xxx.moc"` | 本设计私有类无信号，规避 |
| `Q_OBJECT` 类必须定义在头 | 不能定义在 `.cpp`（除非 include `.moc`） | 公开类都在头 |
| 信号参数类型 | moc 对命名空间类型需完全限定 | 信号声明写 `const axon::Error &` |
| `ILlmSink` 继承 `QObject` | 02 的设计；需要 moc | 放公开头，AUTOMOC 处理 |

### 7.3 智能指针与 move 语义

| 场景 | 选择 | 理由 |
| --- | --- | --- |
| pimpl | `QScopedPointer<Private> d_ptr` | 独占、零共享开销；析构需完整类型 → `.cpp` 定义 |
| 值类型内部共享 | `QExplicitlySharedDataPointer`（如 `Message`，01 允许） | 隐式共享、拷贝廉价 |
| 跨线程共享可变状态 | **不用**；改为值拷贝 + 单线程状态机 | 避免锁与生命周期问题 |
| 观察 `QObject` | `QPointer`（辅助） | 只做"是否已删除"判断，不作跨线程主守卫 |
| `QSharedPointer` | 公开签名不出现 | ABI 与生命周期语义复杂；本设计不需要 |
| C++11 无 `std::make_unique` | `QScopedPointer::reset(new T)` | 5.12/C++11 可用 |

move 语义：

- 隐式共享类型（`QString`/`QByteArray`/`QJsonObject`）move 后源对象为空；信号参数是 `const &`，不做 move。
- 队列投递的 lambda 捕获值拷贝；若捕获大对象用 `std::move` 进 lambda，注意捕获后源不可再用。
- 不返回成员引用（`const Config &config()` 是 01 的设计，调用方不得长期持有引用跨越 `Client` 生命周期）。

### 7.4 其它

| 陷阱 | 对策 |
| --- | --- |
| `QStringLiteral` | cpp-qt-style 禁止；统一 `QString("...")`；热路径用 `static const QString`（C++11 线程安全初始化） |
| 源码编码 | UTF-8 无 BOM；MSVC `/utf-8`；不依赖系统代码页 |
| `QNetworkRequest::setTransferTimeout` | Qt 5.15+；5.12 用适配器 `QTimer` 实现连接/空闲超时（02 §7.3） |
| `QMetaObject::invokeMethod` functor 重载 | Qt 5.10+；5.12 可用；必须传 context object（3.4） |
| `QTimer::singleShot` + context | Qt 5.4+；用 `QTimer::singleShot(0, context, lambda)` |
| `QThreadPool::clear()`/`waitForDone(int)` | Qt 5.2+；5.12 可用 |
| `QAtomicInt` | 用 `QAtomicInt::loadAcquire()`/`storeRelease()` 读取消标志 |
| `QJsonObject` 元类型 | 不同 Qt 版本注册情况不同；本设计不把 `QJsonObject` 直接放信号（放在 `ToolResult`/`ToolCallInfo` 值类型里） |
| `QList` vs `QVector` | 公开 API 统一 `QList`（Qt5 默认），不混用 |
| 定时器精度 | 合并用 16 ms、超时用默认 `CoarseTimer` 足够；不追求毫秒级精度 |
| 中文日志乱码 | 编译 `/utf-8` + 运行时宿主设置；不依赖 `QTextCodec` |

### 7.5 编译门禁

- CMake：最低 **3.16**（R-13），`CXX_STANDARD 11`、`AUTOMOC ON`、`AUTOUIC OFF`、MSVC `/utf-8`、GCC `-fvisibility=hidden`；顶层判断用 `CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR`（不用 3.21 的 `PROJECT_IS_TOP_LEVEL`）；`FetchContent(SOURCE_SUBDIR)` 需 3.18+，3.14～3.17 用 `FetchContent_GetProperties` 回退。
- 双版本 CI：Qt 5.12.6（最低）与 Qt 5.15.x（最新 5.x）各编译一次（阶段 3 起）。
- `HeaderHygiene` 目标只给 `Qt5::Core` 头路径（1.8）。
- 守卫脚本扫描公开头禁用符号（1.7）。

---

## 8. 测试线程模型

### 8.1 骨架

```cpp
// Tests/TestRequestAsync.cpp（示意）
#include <QtTest/QtTest>
#include <QtCore/QPointer>
#include <QtTest/QSignalSpy>

#include <Axon/Client.h>
#include <Axon/Session.h>
#include <Axon/Request.h>

class TestRequestAsync : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void verifyStreamEmitsSingleFinished();
    void verifyDeltaBeforeFinished();
    void verifyStartedQueuedAfterConnect();
    void verifyCancelEmitsOnlyCancelled();
    void verifyTotalTimeoutEmitsFailed();
    void verifyDeleteLaterAfterTerminal();
    void verifyCancelInsideDeltaSlot();
    void verifyToolEventsOnClientThread();
    void verifyApprovalReplyOwnership();
    void verifyClientCreateWithoutEventLoopFails();
    void cleanupTestCase();
};

QTEST_GUILESS_MAIN(TestRequestAsync)   // 无 GUI：不需要 QApplication
#include "TestRequestAsync.moc"
```

### 8.2 异步断言工具

| 工具 | 用法 | 说明 |
| --- | --- | --- |
| `QSignalSpy` | `QSignalSpy spy(request, &axon::Request::finished);` | Qt 5.12 支持成员函数指针构造；对象析构时自动断连 |
| `QSignalSpy::wait(ms)` | `QVERIFY(spy.wait(5000));` | 内部跑局部事件循环，等信号 |
| `QTRY_COMPARE`/`QTRY_VERIFY` | `QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 5000);` | 轮询 + 处理事件；禁止用 `sleep` 断言 |
| `QPointer` | `QPointer<axon::Request> guard(request);` | 验证终态后自动 `deleteLater` |
| `QMetaObject::invokeMethod(..., Qt::BlockingQueuedConnection)` | 测试里切换线程 | **仅测试代码允许**；生产代码禁止 |
| `QTest::qWait` | 仅用于"等一小段再断言"的极端场景 | 优先 `QTRY_*`；禁止 `QThread::sleep` |

### 8.3 测试矩阵

| 编号 | 用例 | 目的 | 关键断言 |
| --- | --- | --- | --- |
| A-01 | 流式成功 | 事件顺序与终态 | `send` 后立即 connect，`started` 仍恰 1 次且早于 `delta`；`delta` 拼接 == `Response` 正文；`finished` 1 次；终态后无信号 |
| A-02 | 终态唯一 | 适配器重复 `onFinished` | `finished` 计数 1；无 `failed`/`cancelled` |
| A-03 | 取消 | 取消路径 | `cancelled` 1 次；无 `finished`/`failed`；`delta` 不晚于 `cancelled` |
| A-04 | 取消兜底 | provider 不确认取消 | `provider.cancelFallbackMs=1000`（合法下限）时，约 900–3000 ms 内 `cancelled` 恰 1 次；有 critical 日志 |
| A-05 | 总时长超时 | 核心域计时 | `requestTimeoutMs=200` 时 `failed(Timeout, detail=total)`；无 `finished` |
| A-06 | 非流式 | 同源解析 | `RequestOptions.stream=false`：`started` → `finished`；公开 `delta` 0 次；`Response` 正文完整 |
| A-07 | 终态后自动释放 | `deleteLater` | `QPointer` 在若干事件循环轮次后为空 |
| A-08 | 槽内取消 | 重入安全 | 在 `delta` 槽里 `cancel()`；`cancelled` 1 次；不崩溃 |
| A-09 | 槽内 `deleteLater` | 生命周期 | 在 `finished` 槽里 `deleteLater`；无崩溃 |
| A-10 | 跨线程连接 | 元类型注册 | 接收者在别的线程，`finished(Response)` 与 `toolApprovalRequested(ToolCallInfo)` 送达 |
| A-11 | 工具事件线程 | 线程亲和 | `toolCallStarted/Finished/ApprovalRequested` 在 Client 线程发射（记录 `QThread::currentThread()`） |
| A-12 | 工具取消 | 协作式取消 | 取消后工具返回 `ToolCancelled`；`toolCallFinished` 仍发出 |
| A-13 | 工具串行 | 并发上限 | `maxParallelCalls=1` 时无并发执行（RecordingTool 记录区间） |
| A-14 | 线程误用 | 亲和校验 | 无事件循环线程 `Client::create` 返回 `nullptr` + `ConfigInvalid`；跨线程调 `setToolEnabled` 在 Release 下返回 `false` + warning（Debug 为断言，测试按构建配置跑） |
| A-15 | 头文件卫生 | 公开头仅 QtCore | `HeaderHygiene` 目标只给 Core 头路径可编译 |
| A-16 | 确认应答所有权 | `ToolApprovalReply` 生命周期 | `complete()` 两次只生效一次；完成/超时/取消后 reply 被 `deleteLater`；handler 不 delete 也不崩溃 |
| A-17 | `started` 队列投递 | R-6 时序 | `QSignalSpy` 在 `send()` 之后创建仍收到 `started`；`send()` 栈内无公开信号 |

假件复用 02/03 的设计：`Tests/fake/FakeLlmProvider.*`（`QMetaObject::invokeMethod(context=sink, QueuedConnection)` 逐条投递，sink 先析构时未投递事件由 Qt 丢弃，可"永不终态"）、`FakeHttpTransport.*`（可控分片喂原始字节）、`FakeTool.*`/`RecordingTool`（延迟/取消/线程记录）、`FakeApprovalHandler`（按脚本允许/拒绝/超时/重复应答，验证 R-10）。

### 8.4 防 flaky（脆弱测试）规则

1. 不 `sleep`、不依赖墙钟；超时用短值（50–200 ms）+ `QTRY_*`。
2. 每个用例只跑一个事件循环；禁止嵌套 `processEvents`。
3. 假件投递顺序确定（`FakeLlmProvider` 用 `QMetaObject::invokeMethod(context=sink, QueuedConnection)` 逐条投递）；随机分片用固定种子。
4. 终态后 `deleteLater` 的断言用 `QTRY_VERIFY(guard.isNull())`，不假设一轮事件循环就删。
5. 跨线程用例的线程在 `cleanup` 里 `quit()` + `wait(5000)`；不使用 `terminate()`。
6. 测试里的 `BlockingQueuedConnection` 只用于"在目标线程创建/销毁对象"，不用于等待业务结果。
7. 网络/文件/进程用例不依赖真实环境：假 Provider、`QTemporaryDir`、假工具（03 §8.1）。

### 8.5 阶段 3 验收

- 全部用例在 Qt 5.12.6 与 5.15.x 通过；无 `sleep`、无真实网络。
- `HeaderHygiene` 编译通过；公开头禁用符号扫描通过。
- 终态唯一性、`started` 队列投递、取消兜底、`deleteLater`、工具事件线程、`ToolApprovalReply` 生命周期六类用例必须有。
- 测试代码不进入库目标（`AXON_BUILD_TESTS` 默认关，01 §4.2）。

---

## 9. 风险与被否决方案

### 9.1 风险表

| 编号 | 风险 | 影响 | 概率 | 缓解 |
| --- | --- | --- | --- | --- |
| R1 | 工具不响应取消，Client 析构被 `QThreadPool` 析构阻塞 | 退出卡顿 | 中 | 03 契约（100 ms 响应）+ 有界等待 2 s + critical 日志；Example 不在事件处理中析构 |
| R2 | QNAM 在 `QCoreApplication` 销毁后仍存活 | 退出崩溃 | 低 | 文档要求先销毁 `Client`；Example 组合根示范；析构时检查 `QCoreApplication::instance()` 并告警 |
| R3 | 跨线程信号元类型未注册 | 事件丢失/警告 | 中 | `Client::create`/`createWithProvider` 统一注册 + A-10 用例 + 文档 |
| R4 | 使用方跨线程直接调 API | 随机崩溃 | 中 | Debug 断言 + Release critical 日志 + 文档（01 L1/L2、R-7） |
| R5 | 使用方在槽内 `processEvents`/删除祖先 | 重入崩溃 | 中 | 状态机挡重复终态 + 文档 + 示例正确写法 |
| R6 | 消费端过慢导致事件队列增长 | 内存/延迟 | 中 | 16 ms 合并 + 8 KiB 冲刷 + 文档建议；02 流上限兜底 |
| R7 | Qt 5.12 与 5.15 信号差异 | 编译/行为差异 | 高 | 版本宏 + 双版本 CI |
| R8 | `Request` 自动 `deleteLater` 与使用方裸指针冲突 | 悬空指针 | 中 | 文档 + 示例用 `QPointer`；终态前有效写进 Doxygen |
| R9 | 工具线程内 `QProcess` 管道死锁 | 工具卡死 | 中 | 等待循环必须持续排空 stdout/stderr（03 §5.4.3）+ 用例 T-22 |
| R10 | 取消兜底时基 `cancelFallbackMs` 默认 30 s，取消终态可能延迟 | 取消反馈慢（正常路径毫秒级） | 低 | provider 确认取消通常毫秒级；兜底只是最后防线；A-04 用短值验证；文档说明 |
| R11 | 跨分册命名/边界漂移 | 评审返工 | 中 | 9.3 已按 R-1～R-14 关闭；03 分册回写后以其最终版为准，04 只引用主文档/01 口径 |
| R12 | MSVC 未加 `/utf-8` | 中文日志/注释乱码 | 中 | 编译门禁（7.5） |

### 9.2 被否决方案

| 方案 | 否决理由 | 替代 |
| --- | --- | --- |
| 库内自管网络 worker 线程（01 初稿） | QNAM 本身异步，多一线程只增加亲和错误面；解析是微秒级；R 表已裁决不设 | QNAM 在 Client 线程事件驱动（3.3） |
| 每请求一个 `QThread` | 线程爆炸、生命周期难管 | 工具线程池 + 事件循环 |
| 工具线程内跑局部 `QEventLoop` 用 QProcess 信号 | 嵌套事件循环、取消/退出顺序难控（03 R7） | 工具线程内轮询等待 |
| 工具端口做成异步（`execute(args, callback)`） | 每个工具都变状态机，取消/超时/并发各写一遍（03 R9） | 同步端口 + 执行器回调 |
| 在 Client 线程 `waitForFinished` 等工具 | 阻塞 UI | 工具线程 + 队列回投 |
| 逐 token 立即发 `delta` | UI O(n²) 重排 | 16 ms 合并 + 8 KiB 冲刷 |
| 公开回调/监听器接口替代信号槽 | 生命周期与线程要自己管；`connect` + lambda 已覆盖 | 信号槽（2.1） |
| 信号参数传 `QObject *`/内部指针 | 生命周期复杂、跨线程必崩 | 值类型（2.3） |
| 用异常传递错误 | Qt5 风格、跨 ABI、槽内异常未定义 | `Error` 值对象 + 终态信号 |
| `QtConcurrent` | 额外模块，违背"公开头仅 QtCore + 最小依赖" | `QThreadPool` |
| 全局单例 `Client` | 多实例/测试隔离/DLL 卸载顺序问题（01 §3.3） | 组合根创建 |
| 库安装 `qInstallMessageHandler` | 污染宿主日志系统 | `QLoggingCategory` + 库内过滤 |
| 阻塞式 `sendSync` | 阻塞 UI，误用成本高 | 不提供；Example 用局部 `QEventLoop` 演示（01 §8） |
| `QStringLiteral` | cpp-qt-style 禁止 | 统一 `QString` |
| 公开头 include `QtNetwork` | 使用方编译依赖被污染 | pimpl + 私有头（1.1） |
| `QSharedPointer` 作 pimpl/公开签名 | 共享语义不必要，ABI 负担 | `QScopedPointer` + 值拷贝 |
| 并行执行同一轮多个工具（v1） | 顺序/回填/取消复杂度翻倍，默认收益低 | 串行（`maxParallelCalls=1`），后续可配（03） |

### 9.3 跨分册口径（已按 R-1～R-14 关闭）

阶段 1 复评提出的跨册冲突已由主文档 §12.4 的 R 表裁决；04 按裁决回写后状态如下：

| 编号 | 原冲突点 | 唯一口径（R 表） | 04 回写状态 |
| --- | --- | --- | --- |
| A1 | 01 初稿"库内自管网络 worker" vs 02"provider 在 Client 线程" | 不设网络线程；QNAM 在 Client 线程事件驱动（01 §7.3） | 已关闭（0.3/3.3） |
| A2 | 01 初稿"工具 execute 立即返回、结果回调" vs 03 同步端口 | 按 03 同步端口，执行器回调 | 已关闭（5.1） |
| A3 | 01 与 02 的 `ErrorCode` 命名不一致；03 的 `ToolCancelled`/`ToolTimeout` 等未收录 | 01 统一分配；02/03 只补枚举项 | 已关闭（6.3 用 `ConfigInvalid`/`Timeout`/`ConfigMissingApiKey` 等） |
| A4 | 总超时归属与命名（`totalTimeoutMs` vs 不设） | 适配器只做连接/空闲；核心域用 `requestTimeoutMs` 做总时长，默认 0（关闭） | 已关闭（3.5/6.3） |
| A5 | `toolApprovalRequested` 归属 | R-11：挂 `Request`，共 8 信号；应答走 `ToolApprovalHandler` | 已关闭（2.2/5.5） |
| A6 | 超时字段命名与默认值（`idleTimeoutMs`/`totalTimeoutMs` vs 03 命名） | 采用 03 命名：`connectTimeoutMs`/`streamIdleTimeoutMs`/`requestTimeoutMs`；取消兜底 `cancelFallbackMs` | 已关闭（0.2/2.4/6.3） |
| A7 | 01 示例 `QStringLiteral` vs cpp-qt-style | 01 已明确禁止 `QStringLiteral`，统一 `QString` | 已关闭（7.4） |
| A8 | `ILlmSink` 是公开头里的 `QObject` 回调接口 | 保留：它是 provider 实现者端口，不违背"应用侧只用信号槽" | 已关闭（1.3/2.1） |
| A9 | 工具事件载荷曾带 `requestId` | R-11：`toolCallStarted`/`toolCallFinished` 用 `callId`/`toolName`（挂在 `Request` 上，`requestId` 冗余）；`toolApprovalRequested` 的 `ToolCallInfo` 保留 `requestId`（确认场景需要） | 已关闭（2.2/5.5） |
| A10 | `Client::create` 重载 `nullptr` 歧义 | R-14/MIN-04：第二工厂改名 `Client::createWithProvider` | 已关闭（0.3/1.6/3.3） |

**残余未决项**：04 侧无。03 分册的 `ToolApprovalReply`、线程亲和、配置字段等回写由 03 的返工版本负责（04 只按主文档/01 口径引用）；若 03 回写后与本分册信号/线程描述冲突，以主文档 §12.4 与 01 §7.3 为准，再同步 04。

---

## 10. 阶段 2 落地清单（接口骨架）

| 项 | 内容 | 验收 |
| --- | --- | --- |
| 公开头 | 主文档 §3.1 的 **13 个头**（`Export.h`/`Version.h`/`Types.h`/`Error.h`/`ProviderConfig.h`/`Config.h`/`ToolPolicy.h`/`Tool.h`/`LlmProvider.h`/`Client.h`/`Session.h`/`Request.h`/`Axon.h`）；`Request.h`/`Client.h`/`Session.h` 用 pimpl；`ToolContext` 析构在 `.cpp` + `Q_DISABLE_COPY`；值类型头写 `Q_DECLARE_METATYPE` | `HeaderHygiene` 只给 Core 头路径可编译 |
| 私有头 | `src/core/private/Client_p.h`、`Session_p.h`、`Request_p.h`、`ToolRegistry.h`；`src/internal/AxonLog.h`、`ThreadCheck.h`、`Version.h`（R-13）；元类型注册在 `src/core/Client.cpp` 的 `registerAxonMetaTypes`（无独立 `MetaTypes.h`） | 不安装、不被公开头 include |
| 元类型 | `Client::create`/`createWithProvider` 内 `qRegisterMetaType`（幂等；含 `Error`/`Response`/`ToolResult`/`ToolCallInfo`） | 跨线程连接用例可送达 |
| 线程骨架 | `QThreadPool` 惰性创建 + 有界析构；QNAM 惰性创建于 Client 线程；`started` 队列投递 | 析构不卡死（假工具 100 ms 响应）；A-17 通过 |
| 信号骨架 | **8 个 `Request` 信号**（含 `toolApprovalRequested`）+ `Client::errorOccurred`；终态单一收口 | 终态唯一性用例（假 provider） |
| 确认应答 | `ToolApprovalHandler` + 库持有的 `ToolApprovalReply`；完成/超时/取消后 `deleteLater` | A-16 用例 |
| CMake | 最低 **3.16**；`AUTOMOC ON`、`AUTOUIC OFF`、`CXX_STANDARD 11`、`/utf-8`、`Qt5::Core` PUBLIC + `Qt5::Network` PRIVATE（`$<LINK_ONLY>`）；顶层判断用 `CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR` | 动态库/静态库两种模式各构建一次（有环境时；否则记"未编译验证"） |
| 守卫 | 公开头仅 QtCore、自包含、禁用符号扫描（01 §5.5 + 1.8） | CTest 用例 |
| 文档 | 本分册的线程规则写进 `AGENTS.md` 高风险区（01 汇总时） | 评审检查 |

---

## 附录 A 术语表

| 中文 | 英文 | 说明 |
| --- | --- | --- |
| 线程亲和 | thread affinity | QObject 属于创建它的线程，事件与定时器在该线程处理 |
| 事件循环 | event loop | 派发事件/定时器/队列连接的循环；本设计中 Client 线程必须有 |
| 信号槽 | signals and slots | Qt 的对象间通知机制；本设计的公开异步出口 |
| 编译防火墙 | pimpl / compiler firewall | 公开头只留指针，私有实现放 `.cpp` |
| 二进制接口 | ABI（Application Binary Interface） | 已编译目标之间的调用约定；本设计只承诺同主版本尽力兼容 |
| 服务端推送事件 | SSE（Server-Sent Events） | `text/event-stream` 流式协议 |
| 背压 | backpressure | 消费端变慢时对生产端的反向压力；Qt 网络无 pushback |
| 合并/节流 | coalescing / throttling | 把高频增量合并成较低频信号 |
| 元类型 | metatype | Qt 运行期类型系统；跨线程队列连接需要注册 |
| 重入 | reentrancy | 槽内嵌套事件循环导致同一逻辑被再次进入 |
| 协作式取消 | cooperative cancellation | 设置标志，由任务在检查点自行退出 |
| 守护定时器 | watchdog timer | 兜底超时；防止取消/终态永久不达 |
| 对象树 | object tree | QObject 父子关系；本设计用显式拆除避免顺序陷阱 |
| 有界等待 | bounded wait | 有上限的阻塞等待；本设计只用于析构宽限 |
