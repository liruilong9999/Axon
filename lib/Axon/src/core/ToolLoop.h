/**
 * @file   ToolLoop.h
 * @brief  工具调用循环（私有组件）：校验 → 策略 → 确认 → 线程池执行 → 按序收口。
 *
 * 设计依据：docs/design_zh.md §5.2、03 分册 §3.6/§4.3/§5.5.2/§7.4～§7.6、
 *           04 分册 §3.2/§5.1～§5.5、主文档 §12.4（R-10）。
 *
 * 职责边界（刻意很窄）：
 * - **做**：把模型给出的一轮 `tool_calls` 变成"按模型顺序回填的执行结果"，
 *   包括参数解析与 Schema 校验（T-05/T-06）、可用性判断（T-03/T-04）、
 *   策略判定（`ToolPolicyImpl`）、宿主确认（A-16 的七项）、线程池调度与并发上限、
 *   同一工具实例串行化、取消传播（A-12/T-25/T-30）。
 * - **不做**：组装请求、写会话历史、发请求级终态信号（都在 `Request`）；
 *   不创建/销毁 `Tool`（所有权归宿主，R-14）。
 *
 * 线程：本对象属于 Client 线程。`advance()`/取消/确认回调都在 Client 线程执行；
 * 工具本体在 `QThreadPool` 的工具线程执行，完成事件经 `invokeMethod` 回投到本对象
 * （以本对象为 context object，本对象先析构时事件被 Qt 丢弃，不会回调野指针）。
 *
 * 确认链路（R-10）：需要确认时本类创建一个 `ToolApprovalReply` 实现（QObject，
 * 父对象为本对象）并只把裸指针借给 handler；完成 / `confirmationTimeoutMs` 超时 /
 * 取消三种情况都会 `deleteLater()` 释放，迟到应答被丢弃。
 *
 * 本文件是私有头（`src/core/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_CORE_TOOLLOOP_H
#define AXON_CORE_TOOLLOOP_H

#include <QtCore/QJsonObject>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QSharedPointer>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <Axon/Error.h>
#include <Axon/Tool.h>
#include <Axon/ToolPolicy.h>
#include <Axon/Types.h>

#include "internal/AxonLog.h"

class QThreadPool;
class QTimer;

namespace axon {

class ToolRegistry;
class ToolJob;  ///< 工具线程任务（定义在 ToolLoop.cpp；需要回投完成事件，故为友元）

/**
 * @brief 一轮工具调用的执行器（Client 线程对象，按请求创建一个实例）。
 *
 * 用法（`RequestPrivate` 内）：
 * @code
 * ToolLoop loop;                       // 父对象为 Request，随请求释放
 * loop.setOptions(options);
 * connect(&loop, &ToolLoop::toolCallFinished, this, ...);
 * loop.beginRound(toolCalls);
 * @endcode
 */
class ToolLoop : public QObject
{
    Q_OBJECT

public:
    /**
     * @brief 运行时依赖与配置快照（构造后只读，按值注入）。
     */
    struct Options
    {
        ToolRegistry *pRegistry = nullptr;              ///< 工具注册表（非拥有；Client 私有实现持有）
        QThreadPool *pPool = nullptr;                   ///< 工具线程池（非拥有；Client 私有实现持有）
        ToolApprovalHandler *pApprovalHandler = nullptr;///< 宿主确认通道（非拥有；可为 nullptr = fail-closed）
        ToolPolicy policy;                              ///< 策略快照（值拷贝）
        QString workspaceRoot;                          ///< 围栏根（来自 Config.tools.workspaceRoot）
        QString requestId;                              ///< 所属请求 ID（日志与确认信息用）
        int maxParallelCalls = 1;                       ///< 并发上限（来自 Config.tools.maxParallelCalls）
        internal::AxonLog log;                          ///< 日志器（值语义）
    };

    /**
     * @brief 构造。
     * @param[in] pParent 父对象（一般是 Request；随父对象释放）
     */
    explicit ToolLoop(QObject *pParent = nullptr);

    /// 析构：停止定时器、释放未完成应答（在途工具由 Client 析构的有界等待兜底）
    ~ToolLoop() override;

    Q_DISABLE_COPY(ToolLoop)

    /**
     * @brief 注入运行时依赖（必须在 `beginRound()` 之前调用一次）。
     * @param[in] options 依赖与配置快照
     */
    void setOptions(const Options &options);

    /**
     * @brief 开始执行一轮 `tool_calls`（按模型返回顺序传入）。
     * @param[in] calls 本轮调用的工具（顺序 = 模型返回顺序，回填也按此顺序）
     * @note 允许在上一轮未结束时调用（工具循环的下一轮），本实现以 `isRunning()` 判重。
     */
    void beginRound(const QList<ToolCall> &calls);

    /**
     * @brief 取消本轮剩余调用（Request 取消时调用）。
     *
     * 语义：未开始的调用立即回填 `ToolCancelled`（不发 `toolCallStarted`）；
     * 在途调用只置协作式取消标志（不强杀线程，04 分册 §5.4）；等待中的确认请求
     * 释放应答对象并按 `ToolCancelled` 收口。
     */
    void cancelRemaining();

    /**
     * @brief 本轮是否还有未收口的调用。
     * @return true 表示仍在执行或等待确认
     */
    bool isRunning() const;

    /**
     * @brief 已完成的工具轮数（诊断用；由 `Request` 统计轮数上限）。
     * @return 轮数
     */
    int completedRounds() const;

    /**
     * @brief 确认应答回投入口（**仅供内部应答对象调用**，宿主不要调用）。
     * @param[in] callIndex 调用下标
     * @param[in] approved  宿主是否允许执行
     */
    void notifyApproval(int callIndex, bool approved);

signals:
    /**
     * @brief 某次调用已通过校验与策略、即将提交工具线程。
     * @param[in] callId   调用 ID
     * @param[in] toolName 工具名
     */
    void toolCallStarted(const QString &callId, const QString &toolName);

    /**
     * @brief 某次调用已收口（成功/失败/取消/拒绝）。
     * @param[in] callId 调用 ID
     * @param[in] result 成功时的结果（失败时为空）
     * @param[in] error  失败/取消原因（成功时为 `NoError`）
     */
    void toolCallFinished(const QString &callId, const axon::ToolResult &result,
                          const axon::Error &error);

    /**
     * @brief 策略要求宿主确认（只做展示；应答走 `ToolApprovalHandler`）。
     * @param[in] info 只读调用信息
     */
    void approvalRequested(const axon::ToolCallInfo &info);

    /**
     * @brief 本轮所有调用都已收口。
     */
    void roundCompleted();

private:
    friend class ToolJob;  ///< 工具线程任务：完成事件回投到 `onJobFinished()`

    /**
     * @brief 单次工具调用的状态机与数据（堆分配，由本对象拥有）。
     */
    struct CallState
    {
        int index = 0;                              ///< 模型返回顺序中的下标
        QString callId;                             ///< 调用 ID
        QString toolName;                           ///< 工具名
        QString argumentsJson;                      ///< 参数 JSON 原文（未经解析）
        QJsonObject arguments;                      ///< 解析后的参数对象（校验后使用）
        Tool *pTool = nullptr;                      ///< 可用工具（为空表示已判定不可用）
        QSharedPointer<ToolContext> context;        ///< 执行上下文（跨线程共享所有权，避免悬空）
        bool prepared = false;                      ///< 是否已完成校验与策略判定
        bool started = false;                       ///< 是否已发 toolCallStarted
        bool inFlight = false;                      ///< 是否已提交工具线程
        bool finished = false;                      ///< 是否已收口（终态唯一）
        bool waitingApproval = false;               ///< 是否正在等待宿主确认
    };

    /**
     * @brief 一步调度结果（决定是否继续推进）。
     */
    enum class Step
    {
        Continue, ///< 已推进（启动或立即收口），可以继续处理下一次调用
        Wait      ///< 需要等外部事件（确认应答 / 在途完成 / 并发上限）
    };

    /**
     * @brief 调度器主循环：准备、确认、提交，直到需要等待或本轮结束。
     */
    void advance();

    /**
     * @brief 校验 + 策略判定 + 确认 + 提交（单次调用）。
     * @param[in,out] pState 调用状态
     * @return Continue 已推进；Wait 需要等外部事件
     */
    Step prepareAndStart(CallState *pState);

    /**
     * @brief 解析参数 JSON（失败填 `ToolInvalidArguments`）。
     * @param[in]  pState 调用状态
     * @param[out] pError 失败原因
     * @return true 参数是合法 JSON 对象
     */
    bool parseArguments(CallState *pState, Error *pError);

    /**
     * @brief 解析工具并按 Schema 校验参数（T-03/T-04/T-05/T-06）。
     * @param[in]  pState 调用状态
     * @param[out] pError 失败原因
     * @return true 可继续做策略判定
     */
    bool resolveAndValidate(CallState *pState, Error *pError);

    /**
     * @brief 提交到工具线程池并发 `toolCallStarted`。
     * @param[in,out] pState 调用状态
     */
    void dispatch(CallState *pState);

    /**
     * @brief 工具线程返回后的收口（在 Client 线程执行）。
     * @param[in] callIndex 调用下标
     * @param[in] result    执行结果
     * @param[in] error     执行错误
     */
    void onJobFinished(int callIndex, const ToolResult &result, const Error &error);

    /**
     * @brief 立即收口一次调用（不发 `toolCallStarted`）。
     * @param[in,out] pState 调用状态
     * @param[in]     code   错误码
     * @param[in]     message 中文短句
     */
    void finishWithoutStart(CallState *pState, ErrorCode code, const QString &message);

    /**
     * @brief 收口一次调用并发出 `toolCallFinished`（终态唯一守卫）。
     * @param[in,out] pState 调用状态
     * @param[in]     result 成功时的结果
     * @param[in]     error  失败原因
     */
    void finishCall(CallState *pState, const ToolResult &result, const Error &error);

    /**
     * @brief 确认超时处理：按拒绝收口（fail-closed）。
     */
    void onConfirmationTimeout();

    /**
     * @brief 释放当前待确认的应答对象（deleteLater）并清空待确认状态。
     */
    void releasePendingReply();

    /**
     * @brief 若所有调用都已收口，发一次 `roundCompleted()`。
     */
    void maybeCompleteRound();

    /**
     * @brief 清空本轮状态（不删除工具对象，工具归宿主所有）。
     */
    void clearCalls();

    Options m_options;                    ///< 依赖与配置快照
    QList<CallState *> m_calls;           ///< 本轮的调用状态（按模型顺序）
    QStringList m_runningToolNames;       ///< 在途工具名（保证同一工具实例不并发）
    QObject *m_pPendingReply = nullptr;   ///< 待确认应答对象（QObject 子对象，非拥有指针）
    QTimer *m_pConfirmTimer = nullptr;    ///< 确认超时定时器（单次）
    int m_prepareIndex = 0;               ///< 下一个待准备的调用
    int m_inFlight = 0;                   ///< 在途调用数
    int m_finishedCount = 0;              ///< 已收口调用数
    int m_pendingApprovalIndex = -1;      ///< 待确认调用下标（-1 表示无）
    int m_completedRounds = 0;            ///< 已完成轮数
    bool m_cancelled = false;             ///< 本轮是否已被取消
    bool m_roundCompletedEmitted = false; ///< 本轮 roundCompleted 是否已发
};

} // namespace axon

#endif // AXON_CORE_TOOLLOOP_H
