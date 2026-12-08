/**
 * @file   LlmProvider.h
 * @brief  协议端口：`LlmProvider`（发起对话 / 取消）与事件回调接口 `ILlmSink`。
 *
 * 设计依据：docs/design_zh.md §3.4、02 分册 §2。
 *
 * 这是 Axon **唯一**的公开可插拔点：换后端 = 实现 `LlmProvider` + 在组合根注入，
 * 核心域一行不改（02 分册 §2.4）。协议差异（OpenAI/DeepSeek 字段、SSE 分帧）
 * 由内置适配器在 `src/adapter/protocol/` 承担，不出现在本头里。
 *
 * 关键不变量（测试会锁死，见 02 分册 §2.1）：
 * 1. 每次 `sendChat` 成功后恰好一个终态：`onFinished` **XOR** `onError` **XOR** `onCancelled`。
 * 2. `onStreamStarted` / `onToolCalls` 各至多一次，且早于终态。
 * 3. 增量只携带**新增**片段，绝不重发；空串不发事件。
 * 4. 所有事件经 `QMetaObject::invokeMethod(..., Qt::QueuedConnection)` 投递到 Client 线程。
 * 5. 投递以 sink 为 **context object**：sink 先析构时未投递事件被自动丢弃，不会回调野指针。
 *
 * 导出（m-14）：`ILlmSink` / `LlmProvider` 都加 `AXON_EXPORT` —— 二者都要**跨 DLL 多态**
 * （库外实现、核心域虚调用、`dynamic_cast`/`typeid`），vtable 与 typeinfo 必须导出。
 */
#ifndef AXON_LLMPROVIDER_H
#define AXON_LLMPROVIDER_H

#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

#include <Axon/Error.h>
#include <Axon/Export.h>
#include <Axon/Types.h>

namespace axon {

/**
 * @brief 协议适配器向核心域回报事件的回调接口（由核心域实现，适配器调用）。
 *
 * 继承 `QObject` 的**唯一**目的是作为队列投递的上下文对象：`invokeMethod` 需要 QObject 锚点，
 * 且以 sink 作 context 才能保证 "sink 先于事件析构时，未投递事件被丢弃"（02 分册 §2.1 第 6 条）。
 * 使用方不需要实现本接口；自定义 provider 只需调用它。
 *
 * 线程与生命周期：
 * - 实现对象必须与 `Client` 处于**同一线程**；所有回调都在该线程（经事件队列）发生。
 * - **所有权**：由核心域创建并拥有（`Client` 的私有实现）；使用方与自定义 provider
 *   **不创建、不删除、不接管所有权**，只在回调里消费事件。
 * - 回调期间**不要** `delete` sink 或 provider：需要收尾时先 `cancel()`，在终态回调里用 `deleteLater()` 安排销毁。
 * - 终态回调之后，适配器不再入队任何事件；已入队未投递的事件随 sink 析构自动丢弃。
 */
class AXON_EXPORT ILlmSink : public QObject
{
    Q_OBJECT

public:
    /**
     * @brief 构造事件接收方（由核心域调用；使用方不应自行构造）。
     * @param pParent 父对象（Qt 父子内存管理）；允许为 `nullptr`。
     */
    explicit ILlmSink(QObject *pParent = nullptr);

    /**
     * @brief 析构：实现定义在库内 `.cpp`（阶段 4）。
     * @note 派生类析构时必须已无在途请求；否则请先 `cancel()` 并等终态，或由 provider 先 `abort`。
     * @note 虚析构 + 导出的 vtable：跨 DLL 派生与本库内销毁都安全。
     */
    ~ILlmSink() override;

    /**
     * @brief 已确认响应可解析（HTTP 200 且帧格式可识别）。
     *
     * 至多一次。非流式请求（`ChatRequest::stream == false`）**不会**收到本回调——
     * 没有流可开始，适配器直接合成一次正文增量再给终态。
     */
    virtual void onStreamStarted() = 0;

    /**
     * @brief 正文增量。
     * @param text 本次**新增**的正文片段；实现方负责拼接，适配器不缓存全文、不重发。
     *
     * 非流式请求走同一路径：适配器在解析完整响应后**恰好合成一次** `onContentDelta(全文)`。
     */
    virtual void onContentDelta(const QString &text) = 0;

    /**
     * @brief 思维链（reasoning）增量，仅思考模式下出现。
     * @param text 本次新增的思维链片段。
     *
     * 不使用思考模式时可以不实现（空实现即可）；它与正文分开上报，便于界面折叠展示。
     */
    virtual void onReasoningDelta(const QString &text) = 0;

    /**
     * @brief 聚合完成的工具调用（至多一次，且早于终态）。
     * @param calls 本轮模型请求调用的工具，按 `index` 升序；每个元素含 id/name/argumentsJson。
     *
     * 流式分片（`tool_calls[].index/id/function.arguments`）由适配器在内部拼接完成，
     * 不逐片上报；`argumentsJson` 原样给出，不在此层求值，解析失败由工具执行层回填错误给模型。
     */
    virtual void onToolCalls(const QList<ToolCall> &calls) = 0;

    /**
     * @brief 成功终态：回合正常结束。
     * @param reason 归一化后的结束原因（`Stop`/`Length`/`ToolCalls` 等）。
     * @param usage  服务端返回的用量；服务端未返回时各字段为 0（不做本地估算）。
     */
    virtual void onFinished(FinishReason reason, const TokenUsage &usage) = 0;

    /**
     * @brief 失败终态。
     * @param error 错误值对象；**不携带正文**——部分结果由已收到的 `onContentDelta` 累加而来。
     *
     * 取消**不走**本回调（走 `onCancelled`），避免"取消"污染错误统计与重试判断。
     */
    virtual void onError(const Error &error) = 0;

    /**
     * @brief 取消终态：调用方 `cancel()` 后请求被终止。
     *
     * 不携带 `Error`；已收到的增量保留（由核心域累加）。与 `onFinished`/`onError` 互斥。
     */
    virtual void onCancelled() = 0;
};

/**
 * @brief 协议端口：把一次对话请求翻译成具体后端协议并异步交付事件。
 *
 * 不继承 `QObject`（避免 moc 依赖与 ABI 负担）；基类纯虚、无数据成员，
 * 因此虚析构允许内联（主文档 §12.4 R-13）。`pimpl` 类才要求析构定义在 `.cpp`。
 *
 * 线程亲和（thread affinity）：
 * - 实例绑定**创建它的线程**（即 Client 线程）；`sendChat` / `cancel` 必须在该线程调用。
 * - 跨线程调用属于使用方误用：Debug 断言；Release 返回 0 并记中文 warning，
 *   **不回调 sink**，由核心域据返回值报 `ConfigInvalid`（02 分册 §2.3、R-7）。
 *
 * 所有权：由**组合根创建**（example 的 `main`）；`Client::createWithProvider` **不接管**所有权，
 * provider 生命周期必须长于 `Client`（`Client` 析构时只 `cancel` 在途请求，不删除 provider）。
 *
 * 约束：方法不得阻塞、不得抛异常穿透（库内异常一律收口为 `Error`）。
 *
 * 导出理由（m-14）：纯虚接口在**库外**实现、由核心域跨 DLL 多态调用，
 * `dynamic_cast`/`typeid` 需要导出的 typeinfo。
 */
class AXON_EXPORT LlmProvider
{
public:
    /**
     * @brief 析构：纯虚接口，允许内联（R-13）。
     * @note 实现方须保证析构时已无在途请求；否则先 `cancel()` 并等终态。
     * @note 本库不删除注入的 provider（所有权归调用方）。
     */
    virtual ~LlmProvider() = default;

    /**
     * @brief 发起一次对话请求，立即返回请求标识。
     * @param request 请求值对象（核心域组装好；适配器只读，不修改）。
     * @param pSink   事件接收方；不得为 `nullptr`，且生命周期必须覆盖到终态回调（或由 sink 自行析构安全兜底）。
     * @return 请求标识（>0）用于 `cancel()` 精确取消；**返回 0 表示拒绝受理**——
     *         通常是参数校验失败、线程误用、缺密钥等本地错误。按约定，返回 0 时
     *         **不会回调任何事件**，由核心域依据自身校验结果报错。
     *
     * 失败时错误码（均由核心域在返回 0 后判定，而非 provider 回调）：
     * - `ConfigInvalid`：请求体无法组装、消息配对错误、线程误用；
     * - `ConfigMissingApiKey`：密钥为空（首次请求前拦截）；
     * - `UnsupportedFeature`：该后端不支持请求要求的能力（如厂商标称不支持流式）。
     * @note 本方法只做校验与登记，网络与定时器都在事件循环内，绝不阻塞调用方线程。
     */
    virtual quint64 sendChat(const ChatRequest &request, ILlmSink *pSink) = 0;

    /**
     * @brief 取消指定请求；立即返回，终态经 sink 的 `onCancelled()` 送达。
     * @param requestId `sendChat` 返回的标识；未知或已结束的 id 为**幂等空操作**（不记错误、不回调）。
     *
     * 取消是异步的：本方法返回不代表已断连；若 provider 在 `provider.cancelFallbackMs`
     * （默认 30000 ms）内仍未给出终态，由核心域强制进 `cancelled()` 并记 critical 日志（R-12）。
     * @note 只置取消标志并请求中断，不阻塞、不等待网络、不得抛异常。
     */
    virtual void cancel(quint64 requestId) = 0;
};

} // namespace axon

#endif // AXON_LLMPROVIDER_H
