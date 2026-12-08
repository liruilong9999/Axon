/**
 * @file   FakeLlmProvider.h
 * @brief  阶段 3 假件：脚本化的 LlmProvider（测试专用；不联网、不起线程、不 sleep）。
 *
 * 设计依据：04 分册 §8.1～§8.4（A-01～A-17）、主文档 §10.1、02 分册 §2.1。
 *
 * 用途：按脚本向 `ILlmSink` 投递事件，驱动 `Request` 状态机；同时记录 `ChatRequest`
 * 与取消调用，供用例断言"请求内容 / 取消次数 / 工具回填后的第二轮请求"。
 *
 * 脚本语义（重要）：
 * - `setScript()` 只服务于**第一次** `sendChat()`；工具回填后的后续往返不投递事件
 *   （由用例用 `sendChatCount()` 断言"确实发生了第二轮"），避免假件把工具循环变成死循环。
 *   `setTurnEvents()` 是加法式替代：第 N 次 `sendChat()` 投递 `turns[N-1]`，供工具循环
 *   （T-31）这类"每轮都要回事件"的用例使用；两者都设置时逐轮脚本优先。
 * - 脚本事件**原样投递**，包括故意重复的终态（A-02 用它验证核心域丢弃重复/迟到终态）。
 *   但重复终态必须用 `setEventsPerTurn()` 放在**同一个队列回调（同一调用栈）**里投递：
 *   核心域在首个终态后 `deleteLater()` 请求对象，跨轮投递的重复终态会随 sink 被 Qt 丢弃，
 *   用例便退化成"重复终态从未发生"的空转（M-04）。
 * - `stream == false` 的请求不投递 `onStreamStarted`（与 `ILlmSink` 契约一致：非流式
 *   没有"流开始"，核心域只把合成的全文增量累加进 `Response`，不发公开 `delta`）。
 * - `cancel()` 丢弃脚本剩余事件；`setConfirmCancel(false)` 时不回调 `onCancelled`，
 *   用于验证核心域的 `provider.cancelFallbackMs` 兜底（A-04）。
 *
 * 投递方式（Delivery）：
 * - `Queued`（默认）：默认一轮事件循环投递一个脚本事件，与真实适配器一致（02 §2.1 第 5 条）；
 *   `setEventsPerTurn(n)` 可让一轮连发 n 个，专门制造"同一调用栈内重复终态"。
 *   逐条推进用 `QMetaObject::invokeMethod(sink, ..., QueuedConnection)` 而不是
 *   `QTimer::singleShot(0)`：sink 先析构时未投递事件由 Qt 自动丢弃，不会回调野指针。
 * - `Direct`：脚本事件在 `sendChat()` 调用栈内依次回调。它违反 provider 契约，只用于把
 *   "取消时丢弃待发增量（N-09）"变成确定性时序；**不要把终态事件放进 Direct 脚本**，
 *   否则会在 `send()` 栈内发公开终态信号（R-6/04 §2.5）。
 *
 * 线程与生命周期：与 Client 同线程调用 `sendChat()`/`cancel()`；provider 必须活过
 * Client（01 §3.2）。队列投递以 sink 为 context object，sink 先析构时未投递事件由
 * Qt 丢弃，不会回调野指针。
 */
#ifndef AXON_TESTS_FAKE_LLM_PROVIDER_H
#define AXON_TESTS_FAKE_LLM_PROVIDER_H

#include <QtCore/QList>
#include <QtCore/QPointer>
#include <QtCore/QString>

#include <Axon/Error.h>
#include <Axon/LlmProvider.h>
#include <Axon/Types.h>

namespace axon {
namespace testing {

/*!
 * @brief 脚本化事件源：按脚本投递 `ILlmSink` 事件，并记录收到的请求。
 *
 * 值语义：不可拷贝（持有 sink 弱引用与请求记录，复制没有意义）。
 */
class FakeLlmProvider : public LlmProvider
{
public:
    /*!
     * @brief 事件的投递方式。
     */
    enum class Delivery
    {
        Queued, ///< 经事件队列投递（默认；与真实适配器契约一致）
        Direct  ///< 在 sendChat() 调用栈内直接回调（仅用于时序确定性用例，勿含终态）
    };

    /*!
     * @brief 一条脚本事件（值类型；由静态工厂构造，避开 C++11 聚合初始化限制）。
     */
    struct Event
    {
        /*!
         * @brief 事件种类，与 ILlmSink 的回调一一对应。
         */
        enum class Type
        {
            StreamStarted,  ///< onStreamStarted()
            ContentDelta,   ///< onContentDelta(text)
            ReasoningDelta, ///< onReasoningDelta(text)
            ToolCalls,      ///< onToolCalls(toolCalls)
            Finished,       ///< onFinished(finishReason, usage)
            Error           ///< onError(error)
        };

        /// 事件种类
        Type type;
        /// 正文/思维链增量文本（ContentDelta / ReasoningDelta 使用）
        QString text;
        /// 聚合完成的工具调用（ToolCalls 使用；成员名避开工厂名 toolCalls()）
        QList<ToolCall> calls;
        /// 结束原因（Finished 使用）
        FinishReason finishReason;
        /// token 用量（Finished 使用）
        TokenUsage usage;
        /// 错误值（Error 使用；成员名避开工厂名 error()）
        Error failure;

        /// 默认构造：StreamStarted + Stop + 空 Error
        Event();

        /**
         * @brief 构造 onStreamStarted 事件。
         * @return 事件值
         */
        static Event streamStarted();

        /**
         * @brief 构造 onContentDelta 事件。
         * @param text 本次新增的正文片段
         * @return 事件值
         */
        static Event contentDelta(const QString &text);

        /**
         * @brief 构造 onReasoningDelta 事件。
         * @param text 本次新增的思维链片段
         * @return 事件值
         */
        static Event reasoningDelta(const QString &text);

        /**
         * @brief 构造 onToolCalls 事件。
         * @param calls 聚合完成的工具调用（按 index 升序）
         * @return 事件值
         */
        static Event toolCalls(const QList<ToolCall> &calls);

        /**
         * @brief 构造 onFinished 事件。
         * @param reason 结束原因（默认 Stop）
         * @param usage  token 用量（默认全 0）
         * @return 事件值
         */
        static Event finished(FinishReason reason = FinishReason::Stop,
                              const TokenUsage &usage = TokenUsage());

        /**
         * @brief 构造 onError 事件。
         * @param error 错误值（code 不应为 NoError）
         * @return 事件值
         */
        static Event error(const Error &error);
    };

    /// 构造：无脚本、队列投递、取消时回调 onCancelled
    FakeLlmProvider();

    /// 析构：不再回调任何 sink（实现定义在 .cpp）
    ~FakeLlmProvider() override;

    /**
     * @brief 设置脚本（只服务于第一次 sendChat()）。
     * @param script 事件列表，按顺序投递
     * @note 必须在 `Session::send()` 之前调用；脚本被第一个请求消费后不再复用。
     */
    void setScript(const QList<Event> &script);

    /**
     * @brief 设置"每轮脚本"：第 N 次 `sendChat()` 投递 `turns[N-1]`。
     * @param turns 每轮的事件列表；轮次从 0 计（第 1 次 `sendChat()` 用 `turns[0]`）
     *
     * 与 `setScript()`/`setEventsPerTurn()` 共存（新能力，旧的单脚本用例语义不变）：
     * - 轮次在 `turns` 范围内时，本轮投递内容取 `turns[轮次]`，`setScript()` 的
     *   "只服务第一次 sendChat"语义不参与；两者都设置时本方法优先；
     * - 轮次越界（`turns` 里没有这一轮）时退回原有行为：只有第一次 `sendChat()`
     *   投递 `setScript()` 的脚本，其余轮不投递事件；
     * - 每轮仍按 `setEventsPerTurn()` 的节奏投递（默认一轮事件循环一个事件）。
     *
     * 轮次判定用 `sendChatCount()`：每调一次 `sendChat()` 计数加 1，第 N 次的轮次是 N-1。
     * sink 先析构时，本轮的未投递事件由 Qt 丢弃（与 `setScript()` 相同，不会回调野指针）。
     */
    void setTurnEvents(const QList<QList<Event> > &turns);

    /**
     * @brief 设置投递方式。
     * @param delivery Queued（默认）/ Direct（仅无终态脚本）
     */
    void setDelivery(Delivery delivery);

    /**
     * @brief 设置"一轮事件循环内连发几个脚本事件"。
     * @param eventsPerTurn 每轮投递的事件数；默认 1（一个事件一轮，与真实适配器一致）；
     *                      小于 1 的值按 1 处理
     * @note 仅 `Queued` 方式使用。**重复终态用例必须调大本值**：核心域在首个终态后
     *       `deleteLater()`，跨轮的重复终态会随 sink 被 Qt 丢弃，到不了核心域（M-04）；
     *       设成脚本长度即可让整段脚本在同一个队列回调里投递完。
     *       本方法只影响投递节奏，不改变事件内容，Direct 方式不受影响。
     */
    void setEventsPerTurn(int eventsPerTurn);

    /**
     * @brief 设置取消时是否回调 onCancelled。
     * @param confirm true（默认）表示立即回报 onCancelled；false 表示"不响应取消"，
     *                由核心域的 cancelFallbackMs 兜底（A-04）
     */
    void setConfirmCancel(bool confirm);

    /**
     * @brief sendChat() 的调用次数（工具回填后的第二轮也算一次）。
     * @return 调用次数
     */
    int sendChatCount() const;

    /**
     * @brief 收到的请求（按调用顺序）。
     * @return ChatRequest 列表副本
     */
    QList<ChatRequest> sentRequests() const;

    /**
     * @brief 最近一次请求的标识。
     * @return sendChat 返回值；尚未收到请求时返回 0
     */
    quint64 lastRequestId() const;

    /**
     * @brief cancel() 收到的请求标识（按调用顺序，重复取消各记一条）。
     * @return 请求标识列表副本
     */
    QList<quint64> cancelCalls() const;

    /**
     * @brief 脚本是否还有**可投递**的事件。
     * @return true 表示还有事件待投递；sink 已析构（Qt 会丢弃未投递事件）时返回 false
     * @note **不要**把它当作"脚本已投递"的证据：sink 在首个终态后被核心域销毁时本方法
     *       立即返回 false，而队列里剩下的重复终态一条都没送到。要证明投递发生过，
     *       用 `deliveredEventCount()`（M-04）。
     */
    bool hasPendingEvents() const;

    /**
     * @brief 某一类事件**真正投递到存活 sink** 的次数（按 provider 生命周期累计）。
     * @param type 事件种类
     * @return 次数；sink 已析构而未投递的事件不计入
     * @note 这是"A-02/A-10 的两个终态都真的到达核心域"的唯一证据：只要某类事件计数
     *       达到脚本里的条数，就说明它们都是在 sink 存活时回调出去的。
     *       工具回填后的第二轮往返不投递脚本事件，所以计数不会被后续请求干扰。
     */
    int deliveredEventCount(Event::Type type) const;

    /**
     * @brief 发起一次请求：登记请求与 sink，并按脚本开始投递事件。
     * @param request 请求值对象（只读，按值保存）
     * @param pSink   事件接收方（非空；空时返回 0 且不投递任何事件）
     * @return 请求标识（>0）；空 sink 时返回 0
     */
    quint64 sendChat(const ChatRequest &request, ILlmSink *pSink) override;

    /**
     * @brief 取消请求：记录调用、丢弃剩余脚本事件，并按 setConfirmCancel() 决定是否回报。
     * @param requestId 请求标识；未知/已结束的 id 为幂等空操作
     */
    void cancel(quint64 requestId) override;

private:
    /**
     * @brief 当前请求是否仍是这次请求（并仍有 sink）。
     * @param requestId 请求标识
     * @return true 表示可以继续投递
     */
    bool isActiveRequest(quint64 requestId) const;

    /**
     * @brief 投递下一个（或本轮配额内的若干个）脚本事件。
     * @param requestId 请求标识
     *
     * Queued 方式下每次调用投递 `eventsPerTurn` 个事件（默认 1）再安排下一轮；Direct
     * 方式下在本栈内连续投递，直到脚本耗尽或遇到终态事件。
     */
    void deliverPendingEvent(quint64 requestId);

    /**
     * @brief 把下一个脚本事件安排到事件队列投递。
     * @param requestId 请求标识
     */
    void scheduleNextTurn(quint64 requestId);

    /**
     * @brief 把一个事件投给当前 sink。
     * @param event 事件值
     */
    void deliver(const Event &event);

    /**
     * @brief 事件是否为终态（onFinished / onError）。
     * @param event 事件值
     * @return true 表示终态事件
     */
    static bool isTerminalEvent(const Event &event);

    QList<Event> m_script;              ///< 当前轮的事件列表（setScript 或 setTurnEvents 选定）
    QList<QList<Event> > m_turnEvents;  ///< 每轮脚本（空表示未启用；索引 = sendChat 次数 - 1）
    Delivery m_delivery;                ///< 投递方式
    int m_eventsPerTurn;                ///< 一轮事件循环投递的事件数（默认 1）
    bool m_confirmCancel;               ///< 取消时是否回调 onCancelled
    bool m_scriptConsumed;              ///< 脚本是否已被消费（首轮选定脚本后为 true）
    bool m_activeStream;                ///< 当前请求是否流式（决定是否投递 onStreamStarted）
    bool m_terminalReached;             ///< 当前请求是否已到终态（含被取消）
    int m_nextEventIndex;               ///< 下一个待投递的脚本下标
    int m_sendChatCount;                ///< sendChat 调用次数
    quint64 m_nextRequestId;            ///< 下一个可用的请求标识
    quint64 m_activeRequestId;          ///< 当前请求标识（0 表示没有）
    QList<ChatRequest> m_sentRequests;  ///< 收到的请求（按调用顺序）
    QList<quint64> m_cancelCalls;       ///< cancel() 收到的请求标识（按调用顺序）
    QList<Event::Type> m_deliveredTypes; ///< 已真正投递到存活 sink 的事件种类（按投递顺序）
    QPointer<ILlmSink> m_activeSink;    ///< 当前请求的事件接收方（弱引用）
};

} // namespace testing
} // namespace axon

#endif // AXON_TESTS_FAKE_LLM_PROVIDER_H
