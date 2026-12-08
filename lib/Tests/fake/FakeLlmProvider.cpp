/**
 * @file   FakeLlmProvider.cpp
 * @brief  FakeLlmProvider 的实现：脚本投递、请求记录与取消处理（阶段 3 测试假件）。
 *
 * 不改公开头、不联网：事件推进只依赖事件队列（Qt::QueuedConnection）。
 * 本文件属于 Tests 目标，不进入库目标（04 分册 §8.5）。
 */
#include "FakeLlmProvider.h"

#include <QtCore/QMetaObject>

namespace axon {
namespace testing {

FakeLlmProvider::Event::Event()
    : type(Type::StreamStarted)
    , finishReason(FinishReason::Stop)
{
}

FakeLlmProvider::Event FakeLlmProvider::Event::streamStarted()
{
    Event event;
    event.type = Type::StreamStarted;
    return event;
}

FakeLlmProvider::Event FakeLlmProvider::Event::contentDelta(const QString &text)
{
    Event event;
    event.type = Type::ContentDelta;
    event.text = text;
    return event;
}

FakeLlmProvider::Event FakeLlmProvider::Event::reasoningDelta(const QString &text)
{
    Event event;
    event.type = Type::ReasoningDelta;
    event.text = text;
    return event;
}

FakeLlmProvider::Event FakeLlmProvider::Event::toolCalls(const QList<ToolCall> &calls)
{
    Event event;
    event.type = Type::ToolCalls;
    event.calls = calls;
    return event;
}

FakeLlmProvider::Event FakeLlmProvider::Event::finished(FinishReason reason,
                                                        const TokenUsage &usage)
{
    Event event;
    event.type = Type::Finished;
    event.finishReason = reason;
    event.usage = usage;
    return event;
}

FakeLlmProvider::Event FakeLlmProvider::Event::error(const Error &error)
{
    Event event;
    event.type = Type::Error;
    event.failure = error;
    return event;
}

FakeLlmProvider::FakeLlmProvider()
    : m_delivery(Delivery::Queued)
    , m_eventsPerTurn(1)
    , m_confirmCancel(true)
    , m_scriptConsumed(false)
    , m_activeStream(true)
    , m_terminalReached(false)
    , m_nextEventIndex(0)
    , m_sendChatCount(0)
    , m_nextRequestId(1)
    , m_activeRequestId(0)
{
}

FakeLlmProvider::~FakeLlmProvider() = default;

void FakeLlmProvider::setScript(const QList<Event> &script)
{
    m_script = script;
}

void FakeLlmProvider::setTurnEvents(const QList<QList<Event> > &turns)
{
    m_turnEvents = turns;
}

void FakeLlmProvider::setDelivery(Delivery delivery)
{
    m_delivery = delivery;
}

void FakeLlmProvider::setEventsPerTurn(int eventsPerTurn)
{
    if (eventsPerTurn < 1) {
        m_eventsPerTurn = 1;                       // 非法值按默认节奏处理，避免"一轮零事件"卡死
        return;
    }
    m_eventsPerTurn = eventsPerTurn;
}

void FakeLlmProvider::setConfirmCancel(bool confirm)
{
    m_confirmCancel = confirm;
}

int FakeLlmProvider::sendChatCount() const
{
    return m_sendChatCount;
}

QList<ChatRequest> FakeLlmProvider::sentRequests() const
{
    return m_sentRequests;
}

quint64 FakeLlmProvider::lastRequestId() const
{
    if (true == m_sentRequests.isEmpty()) {
        return 0;
    }
    return m_activeRequestId;
}

QList<quint64> FakeLlmProvider::cancelCalls() const
{
    return m_cancelCalls;
}

bool FakeLlmProvider::hasPendingEvents() const
{
    if (true == m_activeSink.isNull()) {
        return false;                              // sink 已析构：未投递事件由 Qt 丢弃
    }
    return m_nextEventIndex < m_script.size();
}

int FakeLlmProvider::deliveredEventCount(Event::Type type) const
{
    int count = 0;
    for (const Event::Type delivered : m_deliveredTypes) {
        if (type == delivered) {
            ++count;
        }
    }
    return count;
}

quint64 FakeLlmProvider::sendChat(const ChatRequest &request, ILlmSink *pSink)
{
    ++m_sendChatCount;
    m_sentRequests.append(request);

    const quint64 requestId = m_nextRequestId;
    ++m_nextRequestId;

    if (nullptr == pSink) {
        return 0;                                  // 契约要求非空 sink；防御性拒绝受理
    }

    m_activeRequestId = requestId;
    m_activeSink = pSink;
    m_activeStream = request.stream;
    m_nextEventIndex = 0;
    m_terminalReached = false;

    // 轮次从 0 计：m_sendChatCount 已自增，第 N 次 sendChat 的轮次是 N-1。
    // 轮次在 turns 范围内 → 本轮脚本取 turns[N-1]（setTurnEvents 优先于 setScript）；
    // 越界 → 退回原有语义：只有第一次 sendChat 投递 setScript() 的脚本，其余轮不投递。
    const int turnIndex = m_sendChatCount - 1;
    if (turnIndex < m_turnEvents.size()) {
        m_script = m_turnEvents.at(turnIndex);
    } else if (true == m_scriptConsumed) {
        return requestId;                          // 工具回填后的后续往返：不投递脚本事件
    }
    m_scriptConsumed = true;

    if (Delivery::Direct == m_delivery) {
        deliverPendingEvent(requestId);            // 在 sendChat() 栈内投递（仅无终态脚本）
    } else {
        scheduleNextTurn(requestId);               // 下一个事件循环轮次才开始投递
    }
    return requestId;
}

void FakeLlmProvider::cancel(quint64 requestId)
{
    m_cancelCalls.append(requestId);
    if (requestId != m_activeRequestId) {
        return;                                    // 未知/已结束：幂等空操作
    }

    m_nextEventIndex = m_script.size();             // abort 后不再有增量（provider 侧保证）
    if (true == m_terminalReached) {
        return;                                    // 已终态：不再回调
    }
    m_terminalReached = true;
    if (false == m_confirmCancel) {
        return;                                    // 不响应取消：由核心域 cancelFallbackMs 兜底
    }

    ILlmSink *pSink = m_activeSink.data();
    if (nullptr == pSink) {
        return;
    }
    // 取消确认经事件队列投递：调用栈内只置位，不重入核心域
    QMetaObject::invokeMethod(pSink, [this]() {
        ILlmSink *pCurrentSink = m_activeSink.data();
        if (nullptr != pCurrentSink) {
            pCurrentSink->onCancelled();
        }
    }, Qt::QueuedConnection);
}

bool FakeLlmProvider::isActiveRequest(quint64 requestId) const
{
    return (requestId == m_activeRequestId) && (false == m_activeSink.isNull());
}

void FakeLlmProvider::deliverPendingEvent(quint64 requestId)
{
    if (false == isActiveRequest(requestId)) {
        return;
    }
    ILlmSink *pSink = m_activeSink.data();
    if (nullptr == pSink) {
        return;
    }

    int deliveredThisTurn = 0;
    while (m_nextEventIndex < m_script.size()) {
        const Event event = m_script.at(m_nextEventIndex);
        ++m_nextEventIndex;
        if (Event::Type::StreamStarted == event.type && false == m_activeStream) {
            continue;                              // 非流式：契约上不会收到"流开始"
        }
        if (true == isTerminalEvent(event)) {
            m_terminalReached = true;
        }
        deliver(event);
        ++deliveredThisTurn;

        if (Delivery::Direct == m_delivery) {
            if (true == m_terminalReached) {
                return;                            // Direct：遇到终态即停（不在终态后继续回调）
            }
            continue;                              // Direct：在本调用栈内继续投递
        }
        if (deliveredThisTurn >= m_eventsPerTurn) {
            break;                                 // 队列：本轮配额用完（默认 1 个/轮）
        }
    }
    if (m_nextEventIndex < m_script.size()) {
        scheduleNextTurn(requestId);               // 队列：剩余事件排到下一轮
    }
}

void FakeLlmProvider::scheduleNextTurn(quint64 requestId)
{
    ILlmSink *pSink = m_activeSink.data();
    if (nullptr == pSink) {
        return;
    }
    QMetaObject::invokeMethod(pSink, [this, requestId]() {
        deliverPendingEvent(requestId);
    }, Qt::QueuedConnection);
}

void FakeLlmProvider::deliver(const Event &event)
{
    ILlmSink *pSink = m_activeSink.data();
    if (nullptr == pSink) {
        return;
    }
    switch (event.type) {
    case Event::Type::StreamStarted:
        pSink->onStreamStarted();
        break;
    case Event::Type::ContentDelta:
        pSink->onContentDelta(event.text);
        break;
    case Event::Type::ReasoningDelta:
        pSink->onReasoningDelta(event.text);
        break;
    case Event::Type::ToolCalls:
        pSink->onToolCalls(event.calls);
        break;
    case Event::Type::Finished:
        pSink->onFinished(event.finishReason, event.usage);
        break;
    case Event::Type::Error:
        pSink->onError(event.failure);
        break;
    }
    m_deliveredTypes.append(event.type);           // 证据：该事件确实回调到了存活 sink
}

bool FakeLlmProvider::isTerminalEvent(const Event &event)
{
    return (Event::Type::Finished == event.type) || (Event::Type::Error == event.type);
}

} // namespace testing
} // namespace axon
