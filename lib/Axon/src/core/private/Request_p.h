/**
 * @file   Request_p.h
 * @brief  Request 的私有实现（impl）：状态机、流式合并、工具循环、取消与超时兜底。
 *
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 * 命名遵循 R-13：私有头统一后缀 `_p.h`。改动本文件属于高风险区，须先评审后修改
 * （AGENTS.md §4"异步生命周期"），并补 A-01～A-17 相关用例。
 *
 * 设计要点（04 分册 §2.4/§3.5/§4.3/§5.4、主文档 §7.2/§7.3）：
 * - **单一收口**：只有 `finishWithResponse()` / `finishWithError()` / `finishWithCancelled()`
 *   三个终态函数，内部统一检查 `m_terminalEmitted`；终态后所有迟到事件丢弃；
 * - **状态先置、信号后发**：先置终态标志与状态，再冲刷/丢弃待发增量，最后发终态信号
 *   并 `deleteLater()`；
 * - **`started` 经事件队列投递**（R-6）：`send()` 栈内不发射任何公开信号；
 * - **合并节流**：16 ms 窗口或满 8 KiB 立即冲刷；`finished`/`failed` 前冲刷、
 *   `cancelled` 丢弃待发（N-09）；
 * - **取消兜底**：时基 `provider.cancelFallbackMs`（R-12），到期强制 `cancelled()`
 *   并记 critical 日志；
 * - **总时长**：`requestTimeoutMs` 覆盖含工具循环的整轮，`detail` 标注 `total`。
 *
 * 线程：本类派生自 `ILlmSink`（QObject），归属 Client 线程；provider 事件经队列投递到
 * 本对象，本对象先析构时未投递事件由 Qt 丢弃（不会回调野指针）。所有状态变更都在
 * Client 线程执行。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_REQUEST_P_H
#define AXON_REQUEST_P_H

#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QString>
#include <QtCore/QTimer>

#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/LlmProvider.h>
#include <Axon/Request.h>
#include <Axon/Types.h>

#include "ToolLoop.h"
#include "internal/AxonLog.h"
#include "internal/ThreadCheck.h"

namespace axon {

class Conversation;
class ToolApprovalHandler;
class ToolRegistry;

/**
 * @brief Request 的私有实现，同时充当协议事件的接收方（`ILlmSink`）。
 *
 * 为什么直接继承 `ILlmSink`：核心域需要一个 QObject 作为 provider 队列事件的 context
 * object，而"私有实现"本来就是事件的唯一消费者；再拆一个接收器类只会多一层转发。
 * 本对象由 `Request` 以 `QScopedPointer` 独占（**不**设 QObject 父对象，避免双重释放）。
 */
class RequestPrivate : public ILlmSink
{
public:
    Q_DECLARE_PUBLIC(Request)

    /**
     * @brief 构造私有实现（此时还没有请求数据；`setup()` 注入依赖）。
     * @param[in] qPtr 对应的公开对象（非拥有）
     */
    explicit RequestPrivate(Request *qPtr);

    /// 析构：停止定时器、静默取消（不发射业务信号）
    ~RequestPrivate() override;

    /**
     * @brief 注入装配依赖（由 `Session::send` 在创建后调用一次）。
     * @param[in] config          配置快照（值拷贝，含运行期覆盖后的密钥）
     * @param[in] pProvider       协议实现（非拥有；生命周期长于本请求）
     * @param[in] pConversation   会话历史（非拥有；生命周期长于本请求）
     * @param[in] pRegistry       工具注册表（非拥有；可为 nullptr 表示无工具）
     * @param[in] pPool           工具线程池（非拥有；可为 nullptr）
     * @param[in] pApprovalHandler 宿主确认通道（非拥有；可为 nullptr）
     * @param[in] generation      请求序号（同 Client 内递增，用于生成 ID）
     */
    void setup(const Config &config, LlmProvider *pProvider, Conversation *pConversation,
               ToolRegistry *pRegistry, QThreadPool *pPool,
               ToolApprovalHandler *pApprovalHandler, quint64 generation);

    /**
     * @brief 启动请求（在 `send()` 栈内调用，**不发射任何公开信号**）。
     * @param[in] options 请求级选项
     * @note `started` 与首轮 `sendChat` 都放到事件队列的下一轮（R-6）。
     */
    void begin(const RequestOptions &options);

    /**
     * @brief 取消请求（幂等；同步置位、异步中断）。
     */
    void cancel();

    /**
     * @brief 析构路径的静默取消：只停止定时器与取消底层请求，不发射业务信号。
     */
    void shutdown();

    /**
     * @brief 对外状态。
     * @return `Request::State`；取消过程中仍返回 Running
     */
    Request::State state() const;

    /**
     * @brief 是否仍活动（Created 或 Running/Cancelling）。
     * @return true 表示尚未进入终态
     */
    bool isActive() const;

    /**
     * @brief 请求 ID。
     * @return 非空字符串（终态前稳定）
     */
    QString id() const;

    // ---------------------------- ILlmSink 事件 ----------------------------

    /// @copydoc ILlmSink::onStreamStarted()
    void onStreamStarted() override;

    /// @copydoc ILlmSink::onContentDelta(const QString &)
    void onContentDelta(const QString &text) override;

    /// @copydoc ILlmSink::onReasoningDelta(const QString &)
    void onReasoningDelta(const QString &text) override;

    /// @copydoc ILlmSink::onToolCalls(const QList<ToolCall> &)
    void onToolCalls(const QList<ToolCall> &calls) override;

    /// @copydoc ILlmSink::onFinished(FinishReason, const TokenUsage &)
    void onFinished(FinishReason reason, const TokenUsage &usage) override;

    /// @copydoc ILlmSink::onError(const Error &)
    void onError(const Error &error) override;

    /// @copydoc ILlmSink::onCancelled()
    void onCancelled() override;

private:
    /**
     * @brief 内部状态机（对外只映射 5 个 `Request::State`）。
     */
    enum class InternalState
    {
        Created,    ///< 已创建，尚未启动
        Running,    ///< 运行中（含工具循环）
        Cancelling, ///< 已请求取消，等待终态
        Finished,   ///< 成功终态
        Failed,     ///< 失败终态
        Cancelled   ///< 取消终态
    };

    /// 请求回合的推进方式（诊断用：区分"等 provider"与"等工具"）
    enum class TurnStage
    {
        Provider, ///< 等待 provider 事件
        Tools     ///< 等待工具轮收口
    };

    /**
     * @brief 事件队列下一轮启动：发 `started`、检查密钥、发起首轮请求。
     */
    void startRequest();

    /**
     * @brief 组装并发送当前轮的 `ChatRequest`。
     * @return true 已受理；false 失败（已由收口函数处理）
     */
    bool sendChatTurn();

    /**
     * @brief 按当前配置与选项组装请求（历史快照 + 工具定义 + 采样参数）。
     * @return 请求值对象
     */
    ChatRequest buildChatRequest() const;

    /**
     * @brief 计算本轮应暴露给模型的工具定义。
     * @return 工具定义列表（可能为空）
     */
    QList<ToolSpec> buildToolSpecs() const;

    /**
     * @brief 处理一轮 provider 回合的终态（可能转入工具循环或直接收口）。
     * @param[in] reason 结束原因
     * @param[in] usage  用量
     */
    void handleTurnFinished(FinishReason reason, const TokenUsage &usage);

    /**
     * @brief 把一轮 `tool_calls` 交给工具循环执行。
     * @param[in] calls 模型请求的调用（按模型返回顺序）
     */
    void startToolRound(const QList<ToolCall> &calls);

    /**
     * @brief 工具轮收口回调：写历史、判断轮数上限、发起下一轮或收口。
     */
    void onToolRoundCompleted();

    /**
     * @brief 单个工具调用收口回调（与 `toolCallFinished` 同源）。
     * @param[in] callId 调用 ID
     * @param[in] result 结果
     * @param[in] error  错误
     */
    void onToolCallFinished(const QString &callId, const ToolResult &result, const Error &error);

    /**
     * @brief 追加增量到合并缓冲，必要时立即冲刷。
     * @param[in] text 新增片段（空串忽略）
     */
    void appendDelta(const QString &text);

    /**
     * @brief 冲刷合并缓冲（发一次 `delta`）。
     */
    void flushDelta();

    /**
     * @brief 设置对外状态（内部状态到公开状态的映射）。
     * @param[in] state 内部状态
     */
    void setInternalState(InternalState state);

    /**
     * @brief 成功终态收口。
     * @param[in] response 最终结果
     */
    void finishWithResponse(const Response &response);

    /**
     * @brief 失败终态收口。
     * @param[in] error 错误值
     */
    void finishWithError(const Error &error);

    /**
     * @brief 取消终态收口（丢弃待发增量）。
     */
    void finishWithCancelled();

    /**
     * @brief 终态前的公共准备：置位、停表、断开工具循环信号、取消在途工作。
     */
    void prepareTerminal();

    /**
     * @brief 总时长超时处理（`Timeout` + `detail=total`）。
     */
    void onTotalTimeout();

    /**
     * @brief 取消兜底到期处理（强制 `cancelled()` 并记 critical）。
     */
    void onCancelFallback();

    /**
     * @brief 停止全部定时器。
     */
    void stopTimers();

    /**
     * @brief 计算本轮生效的总时长（毫秒）。
     * @return 0 表示不设总时长
     */
    int effectiveTotalTimeoutMs() const;

    Request *const q_ptr;                  ///< 公开对象（非拥有；q_func() 由 Q_DECLARE_PUBLIC 生成）
    QString m_id;                          ///< 请求 ID（终态前稳定）
    Config m_config;                       ///< 配置快照（含密钥；不写日志）
    LlmProvider *m_pProvider = nullptr;    ///< 协议实现（非拥有）
    Conversation *m_pConversation = nullptr;  ///< 会话历史（非拥有；可为 nullptr）
    ToolRegistry *m_pRegistry = nullptr;   ///< 工具注册表（非拥有）
    ToolApprovalHandler *m_pApprovalHandler = nullptr;  ///< 确认通道（非拥有）
    InternalState m_state = InternalState::Created;  ///< 内部状态机
    RequestOptions m_options;              ///< 请求级选项
    bool m_terminalEmitted = false;        ///< 终态唯一守卫（先置位、后发信号）
    bool m_providerRequestActive = false;  ///< provider 是否有在途请求
    bool m_cancelRequested = false;        ///< 是否已请求取消（幂等守卫）
    quint64 m_providerRequestId = 0;       ///< provider 请求标识（0 表示无）
    TurnStage m_turnStage = TurnStage::Provider;  ///< 当前等待的事件来源

    // ---------------------------- 回合累计数据 ----------------------------
    QString m_content;                     ///< 已收到的正文（拼接结果 == Response 正文）
    QString m_reasoning;                   ///< 已收到的思维链
    QList<ToolCall> m_roundToolCalls;      ///< 本轮模型请求的工具调用（按模型返回顺序）
    QHash<QString, QString> m_toolResults; ///< callId → 回填文本（组装 tool 消息用）
    TokenUsage m_usage;                    ///< 服务端返回的用量（不估算）
    FinishReason m_finishReason = FinishReason::Unknown;  ///< 最近一轮的结束原因
    int m_toolRounds = 0;                  ///< 已执行的工具轮数

    // ---------------------------- 合并节流与定时器 ----------------------------
    QString m_pendingDelta;                ///< 待冲刷的增量（16 ms 窗口内）
    QTimer m_flushTimer;                   ///< 增量冲刷定时器（单次，16 ms）
    QTimer m_totalTimer;                   ///< 总时长定时器（单次，0 = 关闭）
    QTimer m_cancelFallbackTimer;          ///< 取消兜底定时器（单次，R-12）
    ToolLoop *m_pToolLoop = nullptr;       ///< 工具循环（QObject 子对象，随 Request 释放）

    internal::AxonLog m_log;               ///< 日志器（值语义）
    internal::ThreadCheck m_threadCheck;   ///< 线程亲和检查器
};

} // namespace axon

#endif // AXON_REQUEST_P_H
