/**
 * @file   Request.h
 * @brief  一次请求（一轮对话回合）的选项、状态与 8 个异步信号（阶段 2 接口骨架）。
 *
 * 设计依据：docs/design_zh.md §3.5/§3.7、§7.1、04 分册、AGENTS.md。
 * 公开头约束：只 include QtCore；不出现网络/进程/界面类型。
 */
#ifndef AXON_REQUEST_H
#define AXON_REQUEST_H

#include <QtCore/QJsonObject>
#include <QtCore/QObject>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <Axon/Error.h>
#include <Axon/Export.h>
#include <Axon/Tool.h>
#include <Axon/Types.h>

namespace axon {

class RequestPrivate;  ///< 私有实现（impl），定义在 src/core/private/Request_p.h
class Session;         ///< 创建者（Session.h）

/*!
 * @brief 请求级选项（值对象，可拷贝、可跨线程传递）。
 *
 * 字段语义与默认值见各成员注释；空/负值表示“用配置或服务端默认”，
 * 库不会静默把非法值改成合法值。
 */
struct RequestOptions
{
    bool stream = true;              ///< true = SSE 流式（发 delta）；false = 仅终态、无公开 delta
    QString model;                   ///< 覆盖 ProviderConfig::model；空串表示用配置默认
    double temperature = -1.0;       ///< 采样温度；<0 表示不发送、用服务端默认
    int maxTokens = 0;               ///< 最大输出 token；0 表示不发送、用服务端默认
    int totalTimeoutMs = -1;         ///< 整轮总时长覆盖（含工具循环）；-1 用配置，0 = 关闭
    QStringList enabledTools;        ///< 本请求启用的工具名；空 = 用注册表的启用集合
    QJsonObject extraBody;           ///< 请求级厂商扩展字段；顶层键浅覆盖 ProviderConfig::extraBody（R-9）
};

/*!
 * @brief 一次请求（一轮对话回合）的异步事件源与状态机。
 *
 * 线程亲和：由 Session::send 在 Client 线程创建；所有方法只能在 Client 线程调用，
 * 所有信号也在 Client 线程发射（跨线程接收由 Qt 队列连接处理，参数只传值）。
 *
 * 生命周期：默认父对象为 Session；终态（finished/failed/cancelled）信号发射后
 * 库自动 deleteLater()，使用方持有的裸指针仅在终态前有效。终态前直接 delete
 * Request 等价于 cancel()（L4）；禁止在信号槽中直接 delete，使用 deleteLater()。
 *
 * 终态唯一：finished XOR failed XOR cancelled，各至多一次；终态后不再发射任何
 * 信号，迟到的适配器事件被丢弃。
 *
 * 时序：started 经事件队列投递（R-6），不在 send() 栈内同步发射，因此
 * “send 后立即 connect”不会丢信号；started 早于所有 delta 与终态。
 *
 * 取消：cancel() 先在内部置位取消标志（公开 State 仍为 Running），再异步中断
 * 底层连接；取消是独立终态 cancelled()，不携带 Error；取消后不再发射 delta
 * （待发增量直接丢弃），已发出的 delta 不可撤回（作为部分结果保留）。
 * 取消动作在干净的事件循环轮次执行，因此可在 delta 槽里安全调用。
 */
class AXON_EXPORT Request : public QObject
{
    Q_OBJECT
    Q_DECLARE_PRIVATE(Request)
    Q_DISABLE_COPY(Request)

public:
    /*!
     * @brief 对外状态；终态三选一（取消过程中仍显示 Running）。
     */
    enum class State
    {
        Created,    ///< 已创建、尚未发出
        Running,    ///< 运行中（取消中对外仍显示 Running，直到终态）
        Finished,   ///< 成功终态
        Failed,     ///< 失败终态
        Cancelled   ///< 取消终态
    };

    /*!
     * @brief 请求唯一标识。
     * @return 请求 ID（同一 Client 内唯一，用于日志与工具事件关联）；终态前稳定。
     */
    QString id() const;

    /*!
     * @brief 当前对外状态。
     * @return State；取消过程中返回 Running，终态后返回对应终态值。
     */
    State state() const;

    /*!
     * @brief 是否仍在活动（Created 或 Running）。
     * @return true 表示尚未进入终态；false 表示终态已发生（对象可能即将被自动释放）。
     */
    bool isActive() const;

    /*!
     * @brief 取消请求：内部取消中，公开 State 仍为 Running，终态为 cancelled。
     * @note 置位取消标志后异步中断底层连接（不在本调用栈内等终态）。
     *       幂等：取消中或终态后再次调用直接返回。取消是独立终态 cancelled()，
     *       不携带 Error；取消后不再发射 delta（待发增量在终态前丢弃，已发出的
     *       不可撤回）。取消动作在干净的事件循环轮次执行。
     *       删除 Request（delete/deleteLater）等价于取消；不要在信号槽中直接 delete。
     */
    void cancel();

    /*!
     * @brief 析构请求：未进终态时等价于取消（内部静默取消，不再发射业务信号）。
     * @note pimpl 析构在 .cpp 定义（QScopedPointer 需要完整类型，R-13）；
     *       终态后库已自动 deleteLater()，使用方不要 delete Request。
     */
    ~Request() override;

signals:
    /*!
     * @brief 请求已登记、provider 已受理；经事件队列投递（不在 send() 栈内发射）。
     * @note 次数：每回合 1 次；工具回填后的后续往返不重复发。
     *       R-6：send() 返回后立即 connect 不会丢。
     */
    void started();

    /*!
     * @brief 正文增量（已合并、顺序保证、不丢字）。
     * @param[in] text 新增文本片段；值类型、不转移所有权。
     * @note 次数 0..N；仅 RequestOptions::stream=true 时发射；非流式不发。
     *       取消后不再发射新的 delta（已发出的不可撤回，见 04 分册 §2.2）。
     */
    void delta(const QString &text);

    /*!
     * @brief 模型请求调用工具（已通过校验与策略、即将提交执行）。
     * @param[in] callId   调用 ID，与对应 toolCallFinished 匹配。
     * @param[in] toolName 工具名。
     * @note 次数 0..N；每个 callId 一次。参数原文不通过本信号暴露
     *       （确认场景使用 ToolCallInfo，见 toolApprovalRequested）。
     */
    void toolCallStarted(const QString &callId, const QString &toolName);

    /*!
     * @brief 工具执行结束（成功/失败/取消），与 toolCallStarted 一一对应。
     * @param[in] callId 调用 ID。
     * @param[in] result 成功时的结果值；失败时为空（不转移所有权）。
     * @param[in] error  失败/取消原因；error.code == ErrorCode::NoError 表示成功。
     * @note 单个工具失败不自动终止回合；只有回合级错误才发 failed。
     */
    void toolCallFinished(const QString &callId, const axon::ToolResult &result,
                          const axon::Error &error);

    /*!
     * @brief 策略要求宿主确认（只做展示，应答走 ToolApprovalHandler）。
     * @param[in] info 只读调用信息（含 requestId/callId/toolName/已校验参数/reason）。
     * @note 次数 0..N；每次待确认调用一次；未注册 handler 时按拒绝处理（fail-closed）。
     */
    void toolApprovalRequested(const axon::ToolCallInfo &info);

    /*!
     * @brief 成功终态：回合正常结束。
     * @param[in] response 最终结果（正文/usage/finish_reason/toolRounds）；值类型。
     * @note 终态，至多 1 次；发射后 Request 自动 deleteLater()。
     */
    void finished(const axon::Response &response);

    /*!
     * @brief 失败终态：网络/协议/超时/内部错误终止回合。
     * @param[in] error 错误值对象（已脱敏）；不携带正文，
     *                  部分结果以已发射的 delta 为准（R-5）。
     * @note 终态，至多 1 次；发射后 Request 自动 deleteLater()。
     */
    void failed(const axon::Error &error);

    /*!
     * @brief 取消终态：使用方 cancel() 且回合终止；不携带 Error。
     * @note 终态，至多 1 次；发射后 Request 自动 deleteLater()。
     *       取消后不再发射 delta；已发出的 delta 不可撤回，作为部分结果保留。
     */
    void cancelled();

private:
    /*!
     * @brief 私有构造：只允许 Session::send 创建。
     * @param[in] parent QObject 父对象（默认 Session）。
     */
    explicit Request(QObject *parent);

    friend class Session;  ///< 仅 Session 可创建 Request（friend 声明）

    QScopedPointer<RequestPrivate> d_ptr;  ///< 私有实现指针（独占所有权，pimpl）
};

} // namespace axon

#endif // AXON_REQUEST_H
