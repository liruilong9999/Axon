/**
 * @file   Request.cpp
 * @brief  Request 与 RequestPrivate 的实现：状态机、流式合并、工具循环、取消与超时。
 *
 * 设计依据：docs/design_zh.md §7.1～§7.4、§12.4（R-5/R-6/R-12）、04 分册
 *           §2.4/§3.5/§4.3/§4.4/§5.4/§6.3、01 分册 §3.5，以及
 *           `lib/Tests/tst_request_state.cpp`（A-01～A-14、N-09、T-31）与
 *           `lib/Tests/tst_async.cpp`（A-01/A-06/A-10/A-12/A-13/A-17）的契约。
 *
 * 覆盖用例 ↔ 实现点：
 * - A-01 `a01_streamedReply...` / `a01_streamEvents...` → `startRequest()` 队列投递 started、
 *   `onContentDelta()` 累加、`flushDelta()` 合并；
 * - A-02/A-10 重复终态 → `finishWith*()` 的 `m_terminalEmitted` 守卫 + 入口状态检查；
 * - A-03/N-09/A-08 → `cancel()` 幂等、待发增量丢弃、干净轮次生效；
 * - A-04 → `onCancelFallback()`（critical 日志 + 强制 cancelled）；
 * - A-05 → `onTotalTimeout()`（`Timeout` + `detail=total`）；
 * - A-06 → `m_options.stream == false` 时不发公开 `delta`；
 * - A-07/A-09 → 终态后 `deleteLater()`；
 * - A-11/A-12/A-13 → 工具事件由 `ToolLoop` 在 Client 线程转发、取消传播、串行化；
 * - A-14（前半）→ `Client::create` 的事件循环检查（在 Client.cpp）；
 * - A-17 → `begin()` 只投递队列事件，`send()` 栈内不发公开信号；
 * - T-31 → `onToolRoundCompleted()` 的 `maxToolRounds` 判定（`ToolLoopExceeded`）；
 * - T-27 → `startRequest()` 的空密钥本地拦截（`ConfigMissingApiKey`，不发请求）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <Axon/Request.h>

#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QUuid>

#include "Conversation.h"
#include "internal/ThreadCheck.h"
#include "private/Request_p.h"
#include "private/ToolRegistry.h"

namespace axon {

namespace {

/// 增量合并窗口（毫秒，≈60 Hz；04 分册 §4.3）
const int kFlushIntervalMs = 16;

/// 增量合并缓冲上限（字符）；到达即立即冲刷（04 分册 §4.3 的 8 KiB）
const int kMaxPendingDeltaChars = 8 * 1024;

/// 日志模块名（04 分册 §6.4）
const char *const kModule = "axon.request";

/**
 * @brief 结束原因的中文文本（只用于日志与错误消息，不暴露给协议）。
 * @param[in] reason 结束原因
 * @return 中文短句
 */
QString finishReasonText(FinishReason reason)
{
    switch (reason)
    {
    case FinishReason::Stop:
        return QString("stop");
    case FinishReason::Length:
        return QString("length");
    case FinishReason::ToolCalls:
        return QString("tool_calls");
    case FinishReason::ContentFilter:
        return QString("content_filter");
    case FinishReason::InsufficientResource:
        return QString("insufficient_system_resource");
    case FinishReason::Aborted:
        return QString("aborted");
    case FinishReason::Unknown:
        return QString("unknown");
    }
    return QString("unknown");
}

} // namespace

// ============================================================================
// Request 公开接口
// ============================================================================

Request::Request(QObject *pParent)
    : QObject(pParent)
    , d_ptr(new RequestPrivate(this))
{
}

Request::~Request()
{
    // 析构等价于取消：静默收口，不发射业务信号（04 分册 §3.6 铁律 2）
    d_ptr->shutdown();
}

QString Request::id() const
{
    return d_ptr->id();
}

Request::State Request::state() const
{
    return d_ptr->state();
}

bool Request::isActive() const
{
    return d_ptr->isActive();
}

void Request::cancel()
{
    try
    {
        d_ptr->cancel();
    }
    catch (...)
    {
        // 公共边界异常收口（04 分册 §6.2）：取消是协作式尽力而为，不向调用方抛出；
        // 取消标志与兜底定时器已在 RequestPrivate::cancel() 内先行落地。
        d_ptr->m_log.warning(QString(kModule),
                             QString("cancel() 发生内部异常，已忽略（取消尽力而为）"));
    }
}

// ============================================================================
// RequestPrivate：构造与装配
// ============================================================================

RequestPrivate::RequestPrivate(Request *qPtr)
    : ILlmSink(nullptr)
    , q_ptr(qPtr)
    , m_log(LogLevel::Info)
    , m_threadCheck(QThread::currentThread())
{
    // 合并节流：16 ms 单次定时器（首个增量到达时启动）
    m_flushTimer.setSingleShot(true);
    m_flushTimer.setInterval(kFlushIntervalMs);
    connect(&m_flushTimer, &QTimer::timeout, q_ptr, [this]()
    {
        flushDelta();
    });

    // 总时长定时器（单次；0 = 关闭）
    m_totalTimer.setSingleShot(true);
    connect(&m_totalTimer, &QTimer::timeout, q_ptr, [this]()
    {
        onTotalTimeout();
    });

    // 取消兜底定时器（单次；时基 provider.cancelFallbackMs，R-12）
    m_cancelFallbackTimer.setSingleShot(true);
    connect(&m_cancelFallbackTimer, &QTimer::timeout, q_ptr, [this]()
    {
        onCancelFallback();
    });

    // 工具循环：QObject 子对象（随 Request 释放）；信号转发到 Request 的公开信号
    m_pToolLoop = new ToolLoop(qPtr);
    connect(m_pToolLoop, &ToolLoop::toolCallFinished, q_ptr,
            [this](const QString &callId, const ToolResult &result, const Error &error)
    {
        onToolCallFinished(callId, result, error);
    });
    connect(m_pToolLoop, &ToolLoop::toolCallStarted, q_ptr, &Request::toolCallStarted);
    connect(m_pToolLoop, &ToolLoop::toolCallFinished, q_ptr, &Request::toolCallFinished);
    connect(m_pToolLoop, &ToolLoop::approvalRequested, q_ptr, &Request::toolApprovalRequested);
    connect(m_pToolLoop, &ToolLoop::roundCompleted, q_ptr, [this]()
    {
        onToolRoundCompleted();
    });
}

RequestPrivate::~RequestPrivate()
{
    // 不再发射任何业务信号（半析构对象）
    stopTimers();
    disconnect(this, nullptr, nullptr, nullptr);
}

void RequestPrivate::setup(const Config &config, LlmProvider *pProvider,
                           Conversation *pConversation, ToolRegistry *pRegistry,
                           QThreadPool *pPool, ToolApprovalHandler *pApprovalHandler,
                           quint64 generation)
{
    m_config = config;
    m_pProvider = pProvider;
    m_pConversation = pConversation;
    m_pRegistry = pRegistry;
    m_pApprovalHandler = pApprovalHandler;
    m_log = internal::AxonLog(config.logging.level);

    // 请求 ID：uuid 保证同一 Client 内唯一，且不引入全局计数器（库内零全局状态）
    m_id = QString("req-%1-%2")
               .arg(generation)
               .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    // 工具循环的运行时依赖（一次注入，之后只读）
    if (nullptr != m_pToolLoop)
    {
        ToolLoop::Options toolOptions;
        toolOptions.pRegistry = pRegistry;
        toolOptions.pPool = pPool;
        toolOptions.pApprovalHandler = pApprovalHandler;
        toolOptions.policy = config.policy;
        toolOptions.workspaceRoot = config.tools.workspaceRoot;
        toolOptions.requestId = m_id;
        toolOptions.maxParallelCalls = config.tools.maxParallelCalls;
        toolOptions.log = m_log;
        m_pToolLoop->setOptions(toolOptions);
    }
}

void RequestPrivate::begin(const RequestOptions &options)
{
    m_options = options;

    // R-6：send() 栈内不发射任何公开信号；started 与首轮请求都放到事件队列下一轮
    QMetaObject::invokeMethod(q_ptr, [this]()
    {
        startRequest();
    }, Qt::QueuedConnection);
}

// ============================================================================
// RequestPrivate：状态查询
// ============================================================================

Request::State RequestPrivate::state() const
{
    switch (m_state)
    {
    case InternalState::Created:
        return Request::State::Created;
    case InternalState::Running:
    case InternalState::Cancelling:
        // 取消过程中对外仍显示 Running（取消是内部过渡态，04 分册 §2.4）
        return Request::State::Running;
    case InternalState::Finished:
        return Request::State::Finished;
    case InternalState::Failed:
        return Request::State::Failed;
    case InternalState::Cancelled:
        return Request::State::Cancelled;
    }
    return Request::State::Created;
}

bool RequestPrivate::isActive() const
{
    return (false == m_terminalEmitted);
}

QString RequestPrivate::id() const
{
    return m_id;
}

void RequestPrivate::setInternalState(InternalState state)
{
    m_state = state;
}

// ============================================================================
// RequestPrivate：启动与请求组装
// ============================================================================

void RequestPrivate::startRequest()
{
    if ((InternalState::Created != m_state) && (InternalState::Cancelling != m_state))
    {
        // 已在运行的队列回调（重复投递）：忽略
        return;
    }

    // started 必须早于 delta 与终态；此时已在事件循环中（R-6）
    setInternalState(InternalState::Running);
    emit q_ptr->started();

    if (true == m_cancelRequested)
    {
        // 启动前就被取消：发过 started 后立刻进 cancelled（干净轮次，不重入）
        finishWithCancelled();
        return;
    }

    // 总时长从本轮请求开始计（覆盖含工具循环的整轮，01 分册 §3.5）
    const int totalTimeoutMs = effectiveTotalTimeoutMs();
    if (totalTimeoutMs > 0)
    {
        m_totalTimer.start(totalTimeoutMs);
    }

    // 空密钥本地拦截：不发请求（R-3）
    if (true == m_config.provider.apiKey().isEmpty())
    {
        Error error;
        error.code = ErrorCode::ConfigMissingApiKey;
        if (true == m_config.provider.apiKeyEnv.isEmpty())
        {
            error.message = QString("未设置 API Key，请注入密钥后重试");
        }
        else
        {
            error.message = QString("未设置 API Key（环境变量 %1），请注入密钥后重试")
                                .arg(m_config.provider.apiKeyEnv);
        }
        m_log.warning(QString(kModule), error.message);
        finishWithError(error);
        return;
    }

    sendChatTurn();
}

bool RequestPrivate::sendChatTurn()
{
    if (nullptr == m_pProvider)
    {
        Error error;
        error.code = ErrorCode::InternalError;
        error.message = QString("协议实现未装配（内部错误）");
        m_log.critical(QString(kModule), error.message);
        finishWithError(error);
        return false;
    }

    m_turnStage = TurnStage::Provider;
    m_providerRequestId = 0;
    m_providerRequestActive = false;

    const ChatRequest request = buildChatRequest();
    const quint64 requestId = m_pProvider->sendChat(request, this);
    if (0 == requestId)
    {
        Error error;
        error.code = ErrorCode::ConfigInvalid;
        error.message = QString("协议实现拒绝了该请求（线程误用、请求体无法组装或不支持该能力）");
        m_log.warning(QString(kModule), error.message);
        finishWithError(error);
        return false;
    }

    m_providerRequestId = requestId;
    m_providerRequestActive = true;
    return true;
}

ChatRequest RequestPrivate::buildChatRequest() const
{
    ChatRequest request;
    request.model = m_options.model.isEmpty() ? m_config.provider.model : m_options.model;

    if (nullptr != m_pConversation)
    {
        bool compacted = false;
        request.messages = m_pConversation->buildRequestMessages(m_config.context, &compacted);
        if (true == compacted)
        {
            m_log.info(QString(kModule),
                       QString("上下文已按 drop-oldest 压缩，消息数 %1").arg(request.messages.size()));
        }
    }

    request.tools = buildToolSpecs();
    request.stream = m_options.stream;
    request.maxTokens = m_options.maxTokens;
    request.temperature = m_options.temperature;

    // 厂商扩展字段：配置打底 + 请求级顶层键浅覆盖（R-9）
    QJsonObject extraBody = m_config.provider.extraBody;
    const QStringList extraKeys = m_options.extraBody.keys();
    for (int index = 0; index < extraKeys.size(); ++index)
    {
        extraBody.insert(extraKeys.at(index), m_options.extraBody.value(extraKeys.at(index)));
    }
    request.extraBody = extraBody;

    return request;
}

QList<ToolSpec> RequestPrivate::buildToolSpecs() const
{
    QList<ToolSpec> specifications;
    if (nullptr == m_pRegistry)
    {
        return specifications;
    }

    const QList<ToolSpec> available = m_pRegistry->availableTools();
    if (true == m_options.enabledTools.isEmpty())
    {
        // 空 = 用注册表的启用集合（RequestOptions::enabledTools 契约）
        return available;
    }

    for (int index = 0; index < available.size(); ++index)
    {
        if (true == m_options.enabledTools.contains(available.at(index).name))
        {
            specifications.append(available.at(index));
        }
    }
    return specifications;
}

int RequestPrivate::effectiveTotalTimeoutMs() const
{
    // -1 = 用配置；0 = 关闭；>0 = 请求级覆盖（RequestOptions 契约）
    if (m_options.totalTimeoutMs < 0)
    {
        return m_config.provider.requestTimeoutMs;
    }
    return m_options.totalTimeoutMs;
}

// ============================================================================
// RequestPrivate：ILlmSink 事件
// ============================================================================

void RequestPrivate::onStreamStarted()
{
    m_log.debug(QString(kModule), QString("收到流开始事件"));
}

void RequestPrivate::onContentDelta(const QString &text)
{
    if (InternalState::Running != m_state)
    {
        // 终态/取消后的迟到增量丢弃（04 分册 §2.4 第 3 条）
        return;
    }
    if (true == text.isEmpty())
    {
        // 空串不发（02 分册 §5.3 的事件契约）
        return;
    }

    m_content += text;
    if (true == m_options.stream)
    {
        appendDelta(text);
    }
}

void RequestPrivate::onReasoningDelta(const QString &text)
{
    if (InternalState::Running != m_state)
    {
        return;
    }
    m_reasoning += text;
}

void RequestPrivate::onToolCalls(const QList<ToolCall> &calls)
{
    if (InternalState::Running != m_state)
    {
        return;
    }
    // 只记录：真正执行在回合终态之后（本轮可能还有正文增量）
    m_roundToolCalls = calls;
}

void RequestPrivate::onFinished(FinishReason reason, const TokenUsage &usage)
{
    if (InternalState::Running != m_state)
    {
        // 重复终态/取消后的迟到终态：丢弃并记 warning（A-02/A-10 的唯一放行点）
        m_log.warning(QString(kModule), QString("忽略重复或迟到的回合终态"));
        return;
    }
    handleTurnFinished(reason, usage);
}

void RequestPrivate::onError(const Error &error)
{
    if (InternalState::Running != m_state)
    {
        m_log.warning(QString(kModule), QString("忽略迟到错误终态"));
        return;
    }
    m_providerRequestActive = false;
    m_providerRequestId = 0;
    m_log.warning(QString(kModule), QString("回合失败：%1").arg(error.toString()));
    // failed 不携带正文（R-5）：已发 delta 就是部分结果
    finishWithError(error);
}

void RequestPrivate::onCancelled()
{
    if (true == m_terminalEmitted)
    {
        return;
    }
    m_providerRequestActive = false;
    m_providerRequestId = 0;
    finishWithCancelled();
}

void RequestPrivate::handleTurnFinished(FinishReason reason, const TokenUsage &usage)
{
    m_providerRequestActive = false;
    m_providerRequestId = 0;
    m_usage = usage;
    m_finishReason = reason;

    // 异常结束原因 → failed(AbnormalFinish)（04 分册 §6.3）
    if ((FinishReason::ContentFilter == reason) || (FinishReason::InsufficientResource == reason)
        || (FinishReason::Aborted == reason))
    {
        Error error;
        error.code = ErrorCode::AbnormalFinish;
        error.message = QString("回合异常结束（finish_reason=%1）").arg(finishReasonText(reason));
        finishWithError(error);
        return;
    }

    // 模型要求调用工具：先冲刷已生成正文，再进入工具循环（04 分册 §4.4）
    if ((FinishReason::ToolCalls == reason) && (false == m_roundToolCalls.isEmpty()))
    {
        flushDelta();
        startToolRound(m_roundToolCalls);
        return;
    }

    // 正常结束：组装 Response（正文 == 已发 delta 的拼接结果）
    flushDelta();

    Response response;
    response.message.role = MessageRole::Assistant;
    response.message.content = m_content;
    response.message.reasoningContent = m_reasoning;
    response.usage = usage;
    response.finishReason = reason;
    response.toolRounds = m_toolRounds;

    if (nullptr != m_pConversation)
    {
        // 普通回复：把 assistant 消息追加进历史（工具轮的历史在 onToolRoundCompleted 写）
        m_pConversation->appendAssistant(m_content, m_reasoning, QList<ToolCall>());
    }
    finishWithResponse(response);
}

// ============================================================================
// RequestPrivate：工具循环
// ============================================================================

void RequestPrivate::startToolRound(const QList<ToolCall> &calls)
{
    if (nullptr == m_pToolLoop)
    {
        Error error;
        error.code = ErrorCode::InternalError;
        error.message = QString("工具循环未装配（内部错误）");
        finishWithError(error);
        return;
    }

    m_turnStage = TurnStage::Tools;
    m_log.debug(QString(kModule), QString("进入工具轮：%1 个调用").arg(calls.size()));
    // 历史在工具全部收口后才写：取消时不产生 tool 消息（03 分册 §7.6）
    m_pToolLoop->beginRound(calls);
}

void RequestPrivate::onToolCallFinished(const QString &callId, const ToolResult &result,
                                        const Error &error)
{
    // 回填文本：失败时把错误消息给模型（模型据此决定重试或改参数）
    if (true == error.isError())
    {
        m_toolResults.insert(callId, QString("工具调用失败：%1").arg(error.message));
        return;
    }
    m_toolResults.insert(callId, result.text);
}

void RequestPrivate::onToolRoundCompleted()
{
    if (InternalState::Running != m_state)
    {
        if (InternalState::Cancelling == m_state)
        {
            // 工具已全部收口：取消终态在这里收口（保证 toolCallFinished 早于 cancelled）
            finishWithCancelled();
        }
        return;
    }

    ++m_toolRounds;

    // 历史：assistant（带 toolCalls）+ 按模型顺序回填的 tool 消息（02 分册 §6.3）
    if (nullptr != m_pConversation)
    {
        m_pConversation->appendAssistant(m_content, m_reasoning, m_roundToolCalls);
        for (int index = 0; index < m_roundToolCalls.size(); ++index)
        {
            const ToolCall &call = m_roundToolCalls.at(index);
            m_pConversation->appendToolResult(call.id,
                                              m_toolResults.value(call.id, QString("（工具未返回结果）")));
        }
    }

    // 轮数上限（T-31）：用尽后仍有新的 tool_calls → 终止并报 ToolLoopExceeded
    if (m_toolRounds >= m_config.policy.maxToolRounds)
    {
        Error error;
        error.code = ErrorCode::ToolLoopExceeded;
        error.message = QString("工具调用轮数超过上限（maxToolRounds=%1）")
                            .arg(m_config.policy.maxToolRounds);
        m_log.warning(QString(kModule), error.message);
        finishWithError(error);
        return;
    }

    // 下一轮：清空本轮累计（started 不重复发，04 分册 §2.2）
    m_content.clear();
    m_reasoning.clear();
    m_roundToolCalls.clear();
    m_toolResults.clear();
    m_finishReason = FinishReason::Unknown;
    sendChatTurn();
}

// ============================================================================
// RequestPrivate：增量合并
// ============================================================================

void RequestPrivate::appendDelta(const QString &text)
{
    if ((InternalState::Running != m_state) || (true == m_terminalEmitted))
    {
        // 终态/取消后的迟到增量丢弃（N-09）
        return;
    }

    m_pendingDelta += text;
    if (m_pendingDelta.size() >= kMaxPendingDeltaChars)
    {
        // 单帧可能很大：超过 8 KiB 立即冲刷，避免额外延迟与内存峰值
        flushDelta();
        return;
    }
    if (false == m_flushTimer.isActive())
    {
        m_flushTimer.start(kFlushIntervalMs);
    }
}

void RequestPrivate::flushDelta()
{
    m_flushTimer.stop();
    if (true == m_pendingDelta.isEmpty())
    {
        return;
    }

    // 先取副本再清空：槽内 cancel()/deleteLater() 也不会重复发射同一段
    const QString text = m_pendingDelta;
    m_pendingDelta.clear();
    emit q_ptr->delta(text);
}

// ============================================================================
// RequestPrivate：取消与超时
// ============================================================================

void RequestPrivate::cancel()
{
    if (true == m_terminalEmitted)
    {
        return;
    }
    if (false == m_threadCheck.checkCurrentThread("Request::cancel"))
    {
        m_log.warning(QString(kModule), QString("跨线程调用 cancel()，已拒绝（R-7）"));
        return;
    }
    if (true == m_cancelRequested)
    {
        // 幂等：取消中再次调用直接返回（04 分册 §3.5）
        return;
    }
    m_cancelRequested = true;

    if (InternalState::Created == m_state)
    {
        // 尚未启动：由 startRequest() 在干净轮次里发 started 后立刻收口 cancelled
        return;
    }

    setInternalState(InternalState::Cancelling);

    // 1) 取消在途工具（置协作式取消标志；未开始的直接回填 ToolCancelled）
    if (nullptr != m_pToolLoop)
    {
        try
        {
            m_pToolLoop->cancelRemaining();
        }
        catch (...)
        {
            // 工具/槽异常不得阻断后续收口（协作式取消尽力而为）：继续通知 provider 与起步兜底
            m_log.warning(QString(kModule), QString("取消在途工具时发生异常，继续走取消兜底"));
        }
    }

    // 2) 通知 provider 中断（同步返回，终态经 onCancelled 或下面的兜底送达）
    if ((true == m_providerRequestActive) && (nullptr != m_pProvider))
    {
        try
        {
            m_pProvider->cancel(m_providerRequestId);
        }
        catch (...)
        {
            // 适配器异常不得阻断兜底定时器：终态仍由兜底或后续事件送达
            m_log.warning(QString(kModule), QString("通知 provider 取消时发生异常，继续走取消兜底"));
        }
    }

    // 3) 兜底定时器：provider/工具不响应时强制进 cancelled（R-12）
    m_cancelFallbackTimer.start(m_config.provider.cancelFallbackMs);

    // 4) 工具循环阶段（provider 无在途请求）：等工具收口后收口终态
    if (false == m_providerRequestActive)
    {
        if ((nullptr != m_pToolLoop) && (true == m_pToolLoop->isRunning()))
        {
            return;  // onToolRoundCompleted() 负责收口
        }
        if (false == m_terminalEmitted)
        {
            // 取消工具时可能已在工具收口回调里完成终态：这里避免重复收口
            finishWithCancelled();
        }
    }
}

void RequestPrivate::onTotalTimeout()
{
    if (true == m_terminalEmitted)
    {
        return;
    }
    // 总时长超时：中断底层请求与工具，再报 Timeout（detail 标注 total，04 分册 §6.3）
    Error error;
    error.code = ErrorCode::Timeout;
    error.message = QString("请求总时长超过上限");
    error.detail = QString("total");

    if ((true == m_providerRequestActive) && (nullptr != m_pProvider))
    {
        m_pProvider->cancel(m_providerRequestId);
    }
    m_providerRequestActive = false;
    m_providerRequestId = 0;

    m_log.warning(QString(kModule), error.message);
    finishWithError(error);
}

void RequestPrivate::onCancelFallback()
{
    if (true == m_terminalEmitted)
    {
        return;
    }
    // 取消兜底到期：provider/工具都没有给出终态，核心域强制收口（R-12/A-04）
    m_log.critical(QString(kModule), QString("取消兜底超时，强制进入 Cancelled"));
    finishWithCancelled();
}

void RequestPrivate::stopTimers()
{
    m_flushTimer.stop();
    m_totalTimer.stop();
    m_cancelFallbackTimer.stop();
}

void RequestPrivate::prepareTerminal()
{
    // 先置位，防重入（终态信号槽里再调 cancel() 不会二次发射）
    m_terminalEmitted = true;
    stopTimers();

    if (nullptr != m_pToolLoop)
    {
        // 终态之后不再转发工具信号（04 分册 §2.2）；在途工具仍收到协作式取消
        disconnect(m_pToolLoop, nullptr, q_ptr, nullptr);
        m_pToolLoop->cancelRemaining();
    }

    if ((true == m_providerRequestActive) && (nullptr != m_pProvider))
    {
        // 失败/取消路径都要释放底层连接（01 分册 §3.5）
        m_pProvider->cancel(m_providerRequestId);
    }
    m_providerRequestActive = false;
    m_providerRequestId = 0;
}

void RequestPrivate::finishWithResponse(const Response &response)
{
    if (true == m_terminalEmitted)
    {
        m_log.warning(QString(kModule), QString("忽略重复终态（finished）"));
        return;
    }
    prepareTerminal();
    setInternalState(InternalState::Finished);

    // 终态前冲刷：保证所有 delta 拼接结果 == Response 正文（04 分册 §4.4）
    flushDelta();

    emit q_ptr->finished(response);
    q_ptr->deleteLater();
}

void RequestPrivate::finishWithError(const Error &error)
{
    if (true == m_terminalEmitted)
    {
        m_log.warning(QString(kModule), QString("忽略重复终态（failed）"));
        return;
    }
    prepareTerminal();
    setInternalState(InternalState::Failed);

    // failed 前冲刷：已发 delta 即部分结果（R-5，failed 本身不带正文）
    flushDelta();

    emit q_ptr->failed(error);
    q_ptr->deleteLater();
}

void RequestPrivate::finishWithCancelled()
{
    if (true == m_terminalEmitted)
    {
        m_log.warning(QString(kModule), QString("忽略重复终态（cancelled）"));
        return;
    }
    prepareTerminal();
    setInternalState(InternalState::Cancelled);

    // 取消丢弃待发增量（N-09）：取消后不再发 delta，已发出的不可撤回
    m_pendingDelta.clear();
    m_flushTimer.stop();

    emit q_ptr->cancelled();
    q_ptr->deleteLater();
}

void RequestPrivate::shutdown()
{
    // 析构路径：静默取消，不发射任何业务信号（04 分册 §3.6 铁律 2）
    m_terminalEmitted = true;
    stopTimers();
    if ((true == m_providerRequestActive) && (nullptr != m_pProvider))
    {
        m_pProvider->cancel(m_providerRequestId);
    }
    m_providerRequestActive = false;
    m_providerRequestId = 0;
    if (nullptr != m_pToolLoop)
    {
        disconnect(m_pToolLoop, nullptr, q_ptr, nullptr);
        m_pToolLoop->cancelRemaining();
    }
}

} // namespace axon
