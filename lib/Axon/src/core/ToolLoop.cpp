/**
 * @file   ToolLoop.cpp
 * @brief  工具调用循环的实现：参数校验 → 策略 → 确认 → 线程池执行 → 按序收口。
 *
 * 设计依据：docs/design_zh.md §5.2、03 分册 §3.6/§4.3/§5.5.2/§7.4～§7.6、
 *           04 分册 §3.2/§5.1～§5.5、主文档 §12.4（R-10）。
 *
 * 覆盖用例 ↔ 实现点：
 * - `t03_disabledTool_callRejected` → `resolveAndValidate()`：已注册但不可用 → `ToolDisabled`；
 * - `t04_unknownTool_callRejected` → 未注册 → `ToolNotFound`；
 * - `t05_missingArgument_rejected` / `t06_wrongArgumentType_rejected`
 *   → `validateAgainstSchema()`（必填缺失 / 类型不符 → `ToolInvalidArguments`）；
 * - `a16_approvalRequested_onClientThread` / `a16_approve_executesExactlyOnce` /
 *   `a16_reject_deniesExecution` / `a16_duplicateComplete_countsOnce` /
 *   `a16_timeout_releasesReply` / `a16_cancelWhileWaiting_releasesReplyAndLateReplyIgnored` /
 *   `a16_noHandler_deniesImmediately` / `a16_crossThreadReceiver_getsToolCallInfo`
 *   → 确认链路（`prepareAndStart()` + `ApprovalReply` + `onConfirmationTimeout()`）；
 * - `t24_threeToolCalls_pairedInRequestOrder` → `advance()` 的并发上限与"同一工具不并发"；
 * - `t25_cancelAll_marksToolCancelled` / `a12_cancelRunningTool_toolFinishedWithToolCancelled`
 *   / `t30_unregisterWhileBusy_noCrash` → `cancelRemaining()` 的协作式取消；
 * - `a11_toolEvents_emittedOnClientThread` / `a13_serialLimit_twoToolsDoNotOverlap`
 *   → 工具本体在工具线程（`ToolJob`），事件经 `invokeMethod` 回投本对象（Client 线程）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "ToolLoop.h"

#include <QtCore/QAtomicInt>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
#include <QtCore/QRunnable>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>

#include "ToolExecutor.h"
#include "internal/AxonLog.h"
#include "internal/ToolPolicyImpl.h"
#include "private/ToolRegistry.h"

namespace axon {

namespace {

/// 工具线程名（04 分册 §6.5：日志与调试可区分）
const char *const kToolThreadName = "axon-tool";

/// 参数 Schema 里可识别的类型名
const char *const kTypeString = "string";
const char *const kTypeNumber = "number";
const char *const kTypeInteger = "integer";
const char *const kTypeBoolean = "boolean";
const char *const kTypeArray = "array";
const char *const kTypeObject = "object";

/**
 * @brief 按 JSON Schema 极小子集校验参数（03 分册 §3.5）。
 *
 * 支持：`properties.<key>.type`（string/number/integer/boolean/array/object）与
 * `required` 数组。不支持的约束（pattern/minimum 等）忽略——工具实现仍需自行兜底。
 * @param[in]  schema    工具声明的参数 Schema
 * @param[in]  arguments 模型给出的参数对象
 * @param[out] pDetail   失败原因（中文，回填给模型前截断），可为 nullptr
 * @return true 通过；false 不通过
 */
bool validateAgainstSchema(const QJsonObject &schema, const QJsonObject &arguments,
                           QString *pDetail)
{
    const QJsonObject properties = schema.value(QString("properties")).toObject();
    const QStringList propertyNames = properties.keys();
    for (int index = 0; index < propertyNames.size(); ++index)
    {
        const QString propertyName = propertyNames.at(index);
        if (false == arguments.contains(propertyName))
        {
            continue;
        }
        const QJsonObject propertySchema = properties.value(propertyName).toObject();
        const QString declaredType = propertySchema.value(QString("type")).toString();
        if (true == declaredType.isEmpty())
        {
            continue;
        }

        const QJsonValue actual = arguments.value(propertyName);
        bool typeMatched = true;
        if (QString(kTypeString) == declaredType)
        {
            typeMatched = actual.isString();
        }
        else if (QString(kTypeNumber) == declaredType)
        {
            typeMatched = actual.isDouble();
        }
        else if (QString(kTypeInteger) == declaredType)
        {
            typeMatched = actual.isDouble() && (actual.toDouble() == static_cast<double>(actual.toInt()));
        }
        else if (QString(kTypeBoolean) == declaredType)
        {
            typeMatched = actual.isBool();
        }
        else if (QString(kTypeArray) == declaredType)
        {
            typeMatched = actual.isArray();
        }
        else if (QString(kTypeObject) == declaredType)
        {
            typeMatched = actual.isObject();
        }

        if (false == typeMatched)
        {
            if (nullptr != pDetail)
            {
                *pDetail = QString("参数 %1 类型不符（期望 %2）").arg(propertyName, declaredType);
            }
            return false;
        }
    }

    const QJsonArray required = schema.value(QString("required")).toArray();
    for (int index = 0; index < required.size(); ++index)
    {
        const QString requiredName = required.at(index).toString();
        if (true == requiredName.isEmpty())
        {
            continue;
        }
        if (false == arguments.contains(requiredName))
        {
            if (nullptr != pDetail)
            {
                *pDetail = QString("缺少必填参数 %1").arg(requiredName);
            }
            return false;
        }
    }
    return true;
}

} // namespace

/**
 * @brief 一次工具调用的线程池任务（工具线程执行，完成后回投 Client 线程）。
 *
 * 所有权：`QThreadPool::start()` 接管（runnable 自动删除），因此内部不持有裸指针。
 * 取消：只通过 `ToolContext` 的原子标志协作，不强杀线程（04 分册 §5.4）。
 */
class ToolJob : public QRunnable
{
public:
    /**
     * @brief 构造一次执行任务。
     * @param[in] pOwner        结果回投的上下文对象（非拥有）
     * @param[in] callIndex     调用下标（回投时定位状态）
     * @param[in] pTool         工具实例（调用方保证活过本次执行）
     * @param[in] arguments     已校验参数
     * @param[in] context       执行上下文（共享所有权，避免上层先析构导致悬空）
     * @param[in] policy        策略快照（值拷贝）
     * @param[in] workspaceRoot 围栏根
     * @param[in] requestId     所属请求 ID
     * @param[in] callId        本次调用 ID
     */
    ToolJob(ToolLoop *pOwner, int callIndex, Tool *pTool, const QJsonObject &arguments,
            const QSharedPointer<ToolContext> &context, const ToolPolicy &policy,
            const QString &workspaceRoot, const QString &requestId, const QString &callId)
        : m_pOwner(pOwner)
        , m_callIndex(callIndex)
        , m_pTool(pTool)
        , m_arguments(arguments)
        , m_context(context)
        , m_policy(policy)
        , m_workspaceRoot(workspaceRoot)
        , m_requestId(requestId)
        , m_callId(callId)
    {
    }

    /**
     * @brief 执行：同步调工具（可阻塞），完成事件经事件队列回投 Client 线程。
     */
    void run() override
    {
        // 工具线程命名（04 分册 §6.5）：每轮设置一次，便于日志区分线程
        QThread *pThread = QThread::currentThread();
        if (nullptr != pThread)
        {
            pThread->setObjectName(QString(kToolThreadName));
        }

        ToolExecutor executor(m_policy);
        ToolResult result;
        Error error;
        // 8 参调用：必须把围栏根/请求 ID/调用 ID 带进上下文，否则文件/Shell 会 fail-closed
        executor.run(*m_pTool, m_arguments, &result, &error, m_context.data(), m_workspaceRoot,
                     m_requestId, m_callId);

        ToolLoop *pOwner = m_pOwner.data();
        if (nullptr == pOwner)
        {
            // 上层已析构：结果无处回投（工具对象寿命由宿主保证，此处只丢弃结果）
            return;
        }

        // 结果按下标回投；本任务对象在 run() 返回后由线程池删除，因此只捕获值。
        // context object = pOwner：pOwner 先析构时 Qt 丢弃未投递事件，不会回调野指针
        //（Client 析构会先有界等待线程池，正常路径上 pOwner 必然活到任务结束）。
        const int callIndex = m_callIndex;
        QMetaObject::invokeMethod(pOwner, [pOwner, callIndex, result, error]()
        {
            pOwner->onJobFinished(callIndex, result, error);
        }, Qt::QueuedConnection);
    }

private:
    QPointer<ToolLoop> m_pOwner;               ///< 结果回投对象（弱引用，观察上层是否已析构）
    int m_callIndex;                           ///< 调用下标
    Tool *m_pTool;                             ///< 工具实例（非拥有）
    QJsonObject m_arguments;                   ///< 参数副本
    QSharedPointer<ToolContext> m_context;     ///< 执行上下文（共享所有权）
    ToolPolicy m_policy;                       ///< 策略快照
    QString m_workspaceRoot;                   ///< 围栏根
    QString m_requestId;                       ///< 所属请求 ID
    QString m_callId;                          ///< 本次调用 ID
};

namespace {

/**
 * @brief 宿主确认应答对象（R-10）：库创建并持有，handler 只借用裸指针。
 *
 * 释放路径（三种，均由 `ToolLoop` 触发）：应答完成 / 确认超时 / 请求取消 → `deleteLater()`。
 * 线程：`complete()` 可从任意线程调用，内部回投到 Client 线程；`m_acceptFlag` 保证
 * 只生效一次（重复调用记 warning 后丢弃）。迟到的 `complete()` 在对象析构后由 Qt 丢弃
 * （`invokeMethod` 以本对象为 context object）。
 */
class ApprovalReply : public QObject, public ToolApprovalReply
{
public:
    /**
     * @brief 构造应答对象。
     * @param[in] pOwner    所属工具循环（非拥有；同时作为本对象的父对象）
     * @param[in] callIndex 调用下标
     */
    ApprovalReply(ToolLoop *pOwner, int callIndex)
        : QObject(pOwner)
        , m_pOwner(pOwner)
        , m_callIndex(callIndex)
        , m_acceptFlag(0)
    {
    }

    /// 析构（QObject 子对象，随 ToolLoop 释放）
    ~ApprovalReply() override = default;

    /**
     * @brief 应答：true 允许、false 拒绝；只生效一次。
     * @param[in] approved 宿主是否允许本次工具调用
     */
    void complete(bool approved) override
    {
        // 原子置位：重复应答直接丢弃（A-16 第 3 项）
        if (false == m_acceptFlag.testAndSetAcquire(0, 1))
        {
            m_log.warning(QString("axon.tool"), QString("重复的确认应答已忽略"));
            return;
        }

        if (QThread::currentThread() == thread())
        {
            deliver(approved);
            return;
        }

        // 跨线程应答：回投 Client 线程（context object = this，本对象析构后事件被丢弃）
        QMetaObject::invokeMethod(this, [this, approved]()
        {
            deliver(approved);
        }, Qt::QueuedConnection);
    }

private:
    /**
     * @brief 把应答交给工具循环（Client 线程）。
     * @param[in] approved 是否允许
     */
    void deliver(bool approved)
    {
        ToolLoop *pOwner = m_pOwner;
        if (nullptr == pOwner)
        {
            return;
        }
        pOwner->notifyApproval(m_callIndex, approved);
    }

    ToolLoop *m_pOwner;      ///< 所属工具循环（非拥有；同时是 QObject 父对象）
    int m_callIndex;         ///< 调用下标
    QAtomicInt m_acceptFlag; ///< 应答只生效一次的原子标志（0 = 未应答）
    internal::AxonLog m_log; ///< 日志器（值语义；重复应答时记 warning）
};

} // namespace

ToolLoop::ToolLoop(QObject *pParent)
    : QObject(pParent)
    , m_pConfirmTimer(new QTimer(this))
{
    // 确认超时定时器：单次触发，超时按拒绝处理（fail-closed）
    m_pConfirmTimer->setSingleShot(true);
    connect(m_pConfirmTimer, &QTimer::timeout, this, &ToolLoop::onConfirmationTimeout);
}

ToolLoop::~ToolLoop()
{
    // 停止定时器；应答对象是 QObject 子对象，随本对象析构自动释放
    if (nullptr != m_pConfirmTimer)
    {
        m_pConfirmTimer->stop();
    }
    m_pPendingReply = nullptr;
    clearCalls();
}

void ToolLoop::setOptions(const Options &options)
{
    m_options = options;
}

bool ToolLoop::isRunning() const
{
    return (m_finishedCount < m_calls.size());
}

int ToolLoop::completedRounds() const
{
    return m_completedRounds;
}

void ToolLoop::beginRound(const QList<ToolCall> &calls)
{
    clearCalls();
    m_calls.reserve(calls.size());
    for (int index = 0; index < calls.size(); ++index)
    {
        CallState *pState = new CallState();
        pState->index = index;
        pState->callId = calls.at(index).id;
        pState->toolName = calls.at(index).name;
        pState->argumentsJson = calls.at(index).argumentsJson;
        // 执行上下文：跨线程共享所有权，避免上层先析构时工具线程读到悬空对象
        pState->context = QSharedPointer<ToolContext>(new ToolContext());
        m_calls.append(pState);
    }

    m_prepareIndex = 0;
    m_inFlight = 0;
    m_finishedCount = 0;
    m_pendingApprovalIndex = -1;
    m_cancelled = false;
    m_roundCompletedEmitted = false;

    m_options.log.debug(QString("axon.tool"),
                        QString("开始工具轮：%1 个调用").arg(m_calls.size()));
    advance();
}

void ToolLoop::cancelRemaining()
{
    if (true == m_cancelled)
    {
        return;
    }
    m_cancelled = true;
    m_pConfirmTimer->stop();

    // 等待中的确认：释放应答对象（R-10 的第三条释放路径），该调用按取消收口
    if (m_pendingApprovalIndex >= 0)
    {
        const int pendingIndex = m_pendingApprovalIndex;
        m_pendingApprovalIndex = -1;
        releasePendingReply();
        CallState *pPending = m_calls.at(pendingIndex);
        pPending->waitingApproval = false;
        finishWithoutStart(pPending, ErrorCode::ToolCancelled, QString("工具调用已取消"));
    }

    for (int index = 0; index < m_calls.size(); ++index)
    {
        CallState *pState = m_calls.at(index);
        if (true == pState->finished)
        {
            continue;
        }
        if (true == pState->inFlight)
        {
            // 在途：只置协作式取消标志，等工具自己返回（04 分册 §5.4）
            ToolExecutor::requestCancellation(pState->context.data());
            continue;
        }
        // 未开始：直接回填 ToolCancelled（不经过 toolCallStarted，03 §7.4）
        finishWithoutStart(pState, ErrorCode::ToolCancelled, QString("工具调用已取消"));
    }

    maybeCompleteRound();
}

void ToolLoop::notifyApproval(int callIndex, bool approved)
{
    if ((callIndex < 0) || (callIndex >= m_calls.size()))
    {
        return;
    }
    if (callIndex != m_pendingApprovalIndex)
    {
        // 迟到/重复应答：对象已释放或本轮已收口，直接丢弃（R-10）
        return;
    }

    m_pConfirmTimer->stop();
    m_pendingApprovalIndex = -1;
    releasePendingReply();

    CallState *pState = m_calls.at(callIndex);
    pState->waitingApproval = false;
    if (true == m_cancelled)
    {
        finishWithoutStart(pState, ErrorCode::ToolCancelled, QString("工具调用已取消"));
        maybeCompleteRound();
        return;
    }

    if (false == approved)
    {
        finishWithoutStart(pState, ErrorCode::ToolConfirmationDenied, QString("宿主拒绝了该工具调用"));
        ++m_prepareIndex;
        advance();
        return;
    }

    // 批准：发 started + 提交工具线程（此时才进入执行阶段）
    dispatch(pState);
    ++m_prepareIndex;
    advance();
}

void ToolLoop::advance()
{
    while ((false == m_cancelled) && (m_prepareIndex < m_calls.size()))
    {
        if (m_pendingApprovalIndex >= 0)
        {
            // 已有待确认调用：一次只等一个应答（简化调度，避免多弹窗争用）
            return;
        }
        if (m_inFlight >= m_options.maxParallelCalls)
        {
            return;
        }

        CallState *pState = m_calls.at(m_prepareIndex);
        if (true == pState->finished)
        {
            ++m_prepareIndex;
            continue;
        }
        if ((true == pState->inFlight) || (true == pState->waitingApproval))
        {
            ++m_prepareIndex;
            continue;
        }
        // 同一工具实例不并发（03 §7.1）：等它退出在途集合后再提交
        if (true == m_runningToolNames.contains(pState->toolName))
        {
            return;
        }

        const Step step = prepareAndStart(pState);
        if (Step::Wait == step)
        {
            return;
        }
        ++m_prepareIndex;
    }

    maybeCompleteRound();
}

ToolLoop::Step ToolLoop::prepareAndStart(CallState *pState)
{
    if (false == pState->prepared)
    {
        Error error;
        if (false == resolveAndValidate(pState, &error))
        {
            finishWithoutStart(pState, error.code, error.message);
            return Step::Continue;
        }

        // 策略判定：Deny 先拦；RequireConfirmation 转入确认链路（A-16）
        const ToolPolicyImpl policyImpl(m_options.policy);
        const PolicyDecision decision = policyImpl.evaluate(pState->toolName, pState->arguments);
        if (PolicyDecision::Deny == decision)
        {
            m_options.log.warning(QString("axon.tool"),
                                  QString("策略拒绝工具调用：%1").arg(pState->toolName));
            finishWithoutStart(pState, ErrorCode::ToolPolicyDenied,
                               QString("策略拒绝执行该工具调用（危险命令或不在白名单内）"));
            return Step::Continue;
        }
        if (PolicyDecision::RequireConfirmation == decision)
        {
            // 未注册 handler：按拒绝处理（fail-closed），不等待确认超时
            if (nullptr == m_options.pApprovalHandler)
            {
                finishWithoutStart(pState, ErrorCode::ToolConfirmationDenied,
                                   QString("需要宿主确认但未注册确认处理器（按拒绝处理）"));
                return Step::Continue;
            }

            ToolCallInfo info;
            info.requestId = m_options.requestId;
            info.callId = pState->callId;
            info.toolName = pState->toolName;
            info.arguments = pState->arguments;
            info.reason = policyImpl.confirmationReason(pState->toolName, pState->arguments);
            if (true == info.reason.isEmpty())
            {
                info.reason = QString("该工具调用需要宿主确认后才能执行");
            }

            pState->waitingApproval = true;
            m_pendingApprovalIndex = pState->index;
            ApprovalReply *pReply = new ApprovalReply(this, pState->index);
            m_pPendingReply = pReply;
            m_pConfirmTimer->start(m_options.policy.confirmationTimeoutMs);

            // 展示事件先发，handler 随后收到应答对象（04 分册 §5.1 顺序）
            emit approvalRequested(info);
            try
            {
                m_options.pApprovalHandler->requestApproval(info, pReply);
            }
            catch (...)
            {
                // 宿主 handler 抛异常：按拒绝收口（fail-closed），异常不穿透事件循环（04 分册 §6.2）。
                // notifyApproval(false) 与"宿主调用 complete(false)"同一路径：释放应答对象、
                // 停确认定时器、回填 ToolConfirmationDenied；若 handler 已先应答则此处为空操作。
                m_options.log.warning(QString("axon.tool"),
                                      QString("宿主确认处理器抛出异常，按拒绝处理：%1")
                                          .arg(pState->toolName));
                notifyApproval(pState->index, false);
            }
            return Step::Wait;
        }

        pState->prepared = true;
    }

    dispatch(pState);
    return Step::Continue;
}

bool ToolLoop::parseArguments(CallState *pState, Error *pError)
{
    pState->arguments = QJsonObject();
    if (true == pState->argumentsJson.isEmpty())
    {
        // 空串按空对象处理（无参工具的常见形态）
        return true;
    }

    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(pState->argumentsJson.toUtf8(), &parseError);
    if (QJsonParseError::NoError != parseError.error)
    {
        *pError = Error();
        pError->code = ErrorCode::ToolInvalidArguments;
        pError->message = QString("工具参数不是合法 JSON");
        pError->detail = parseError.errorString();
        return false;
    }
    if (false == document.isObject())
    {
        *pError = Error();
        pError->code = ErrorCode::ToolInvalidArguments;
        pError->message = QString("工具参数必须是 JSON 对象");
        return false;
    }
    pState->arguments = document.object();
    return true;
}

bool ToolLoop::resolveAndValidate(CallState *pState, Error *pError)
{
    // 1) 参数解析（不是合法 JSON 对象 → ToolInvalidArguments，工具不执行）
    if (false == parseArguments(pState, pError))
    {
        return false;
    }

    ToolRegistry *pRegistry = m_options.pRegistry;
    if (nullptr == pRegistry)
    {
        *pError = Error();
        pError->code = ErrorCode::InternalError;
        pError->message = QString("工具注册表未装配（内部错误）");
        return false;
    }

    // 2) 未注册 → ToolNotFound；已注册但被禁用/被过滤 → ToolDisabled（03 §4.3 实时状态）
    if (false == pRegistry->contains(pState->toolName))
    {
        *pError = Error();
        pError->code = ErrorCode::ToolNotFound;
        pError->message = QString("工具未注册：%1").arg(pState->toolName);
        return false;
    }
    Tool *pTool = pRegistry->findAvailableTool(pState->toolName);
    if (nullptr == pTool)
    {
        *pError = Error();
        pError->code = ErrorCode::ToolDisabled;
        pError->message = QString("工具不可用（已禁用或不在白名单内）：%1").arg(pState->toolName);
        return false;
    }

    // 3) Schema 校验（T-05/T-06）：失败直接回填，不进策略与执行
    QString detail;
    if (false == validateAgainstSchema(pTool->parametersSchema(), pState->arguments, &detail))
    {
        *pError = Error();
        pError->code = ErrorCode::ToolInvalidArguments;
        pError->message = QString("工具参数不合法：%1").arg(detail);
        return false;
    }

    pState->pTool = pTool;
    return true;
}

void ToolLoop::dispatch(CallState *pState)
{
    if (nullptr == m_options.pPool)
    {
        // 线程池未装配属内部错误：按失败收口，避免请求永远挂起
        m_options.log.critical(QString("axon.tool"), QString("工具线程池未装配，已按内部错误收口"));
        finishWithoutStart(pState, ErrorCode::InternalError, QString("工具线程池未装配（内部错误）"));
        return;
    }

    pState->prepared = true;
    pState->started = true;
    pState->inFlight = true;
    ++m_inFlight;
    m_runningToolNames.append(pState->toolName);
    if (nullptr != m_options.pRegistry)
    {
        // 忙标记：Client::isToolBusy() 的数据来源（t30 依赖）
        m_options.pRegistry->markCallStarted(pState->toolName);
    }

    emit toolCallStarted(pState->callId, pState->toolName);

    ToolJob *pJob = new ToolJob(this, pState->index, pState->pTool, pState->arguments,
                                pState->context, m_options.policy, m_options.workspaceRoot,
                                m_options.requestId, pState->callId);
    m_options.pPool->start(pJob);
}

void ToolLoop::onJobFinished(int callIndex, const ToolResult &result, const Error &error)
{
    if ((callIndex < 0) || (callIndex >= m_calls.size()))
    {
        return;
    }
    CallState *pState = m_calls.at(callIndex);
    if (true == pState->finished)
    {
        // 终态唯一：迟到的完成事件丢弃（取消路径已收口过）
        return;
    }

    if (true == pState->inFlight)
    {
        pState->inFlight = false;
        --m_inFlight;
    }
    m_runningToolNames.removeAll(pState->toolName);
    if (nullptr != m_options.pRegistry)
    {
        m_options.pRegistry->markCallFinished(pState->toolName);
    }

    finishCall(pState, result, error);
    advance();
}

void ToolLoop::finishWithoutStart(CallState *pState, ErrorCode code, const QString &message)
{
    Error error;
    error.code = code;
    error.message = message;
    finishCall(pState, ToolResult(), error);
}

void ToolLoop::finishCall(CallState *pState, const ToolResult &result, const Error &error)
{
    if (true == pState->finished)
    {
        return;
    }
    pState->finished = true;
    ++m_finishedCount;

    if (true == error.isError())
    {
        m_options.log.warning(QString("axon.tool"),
                              QString("工具调用失败：%1（%2）")
                                  .arg(pState->toolName, error.toString()));
    }
    else
    {
        m_options.log.debug(QString("axon.tool"),
                            QString("工具调用完成：%1").arg(pState->toolName));
    }

    emit toolCallFinished(pState->callId, result, error);
}

void ToolLoop::onConfirmationTimeout()
{
    if (m_pendingApprovalIndex < 0)
    {
        return;
    }
    const int pendingIndex = m_pendingApprovalIndex;
    m_pendingApprovalIndex = -1;
    releasePendingReply();

    CallState *pState = m_calls.at(pendingIndex);
    pState->waitingApproval = false;
    m_options.log.warning(QString("axon.tool"),
                          QString("宿主确认超时，按拒绝处理：%1").arg(pState->toolName));
    finishWithoutStart(pState, ErrorCode::ToolConfirmationTimeout, QString("宿主确认超时（按拒绝处理）"));
    ++m_prepareIndex;
    advance();
}

void ToolLoop::releasePendingReply()
{
    QObject *pReply = m_pPendingReply;
    m_pPendingReply = nullptr;
    if (nullptr == pReply)
    {
        return;
    }

    // R-10：应答完成 / 超时 / 取消三条释放路径统一走 deleteLater()（对象是本对象的 QObject 子对象）
    pReply->deleteLater();
}

void ToolLoop::maybeCompleteRound()
{
    if (true == m_roundCompletedEmitted)
    {
        return;
    }
    if (m_finishedCount < m_calls.size())
    {
        return;
    }
    m_roundCompletedEmitted = true;
    ++m_completedRounds;
    m_options.log.debug(QString("axon.tool"),
                        QString("工具轮结束：%1 个调用已收口").arg(m_calls.size()));
    emit roundCompleted();
}

void ToolLoop::clearCalls()
{
    for (int index = 0; index < m_calls.size(); ++index)
    {
        delete m_calls.at(index);
    }
    m_calls.clear();
    m_runningToolNames.clear();
}

} // namespace axon
