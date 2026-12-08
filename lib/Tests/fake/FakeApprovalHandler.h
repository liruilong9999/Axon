/**
 * @file   FakeApprovalHandler.h
 * @brief  测试假件：可脚本化允许/拒绝/不应答/重复应答的宿主确认通道（ToolApprovalHandler）。
 *
 * 设计依据：03 分册 §5.5.2（R-10 所有权与释放）、§8.2（假件清单：FakeApprovalHandler）、
 *           04 分册 §8.3 A-16（确认应答所有权）、§8.5（阶段 3 必须落地的六类用例）。
 *
 * 用途：Client 级确认链路用例（tst_approval.cpp）——用真实公开链路
 *       （Client::setToolApprovalHandler + Request::toolApprovalRequested +
 *       FakeLlmProvider 发出的 tool_call）验证应答只生效一次、超时/取消后 reply 被释放。
 *
 * 线程：`requestApproval()` 只在 Client 线程被调用（库契约）；本假件记录该线程供断言。
 *       用例可在测试线程调用 `completeStored()` 模拟"宿主异步应答"（含取消后的迟到应答）。
 *
 * 所有权：handler 不 delete reply（R-10）；本假件只保存裸指针 + `QPointer` 观察释放，
 *         调用前用 `QPointer` 判空，避免用例访问已释放对象。
 *
 * 本文件**未编译验证**（阶段 3 仓库无 Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_TESTS_FAKE_FAKEAPPROVALHANDLER_H
#define AXON_TESTS_FAKE_FAKEAPPROVALHANDLER_H

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QString>

#include <Axon/Tool.h>

class QThread;

namespace axon {
namespace testing {

/**
 * @brief 可脚本化的确认处理器：按 Behavior 决定如何应答（或故意不应答）。
 */
class FakeApprovalHandler : public ToolApprovalHandler
{
public:
    /**
     * @brief 应答行为（一次 requestApproval 内的动作）。
     */
    enum class Behavior
    {
        Approve,     ///< 立即回复允许（complete(true)）
        Reject,      ///< 立即回复拒绝（complete(false)）
        NoReply,     ///< 故意不应答：用于确认超时（confirmationTimeoutMs）与取消用例
        ApproveTwice ///< 连续两次 complete(true)：验证重复应答只生效一次、不重复执行
    };

    /**
     * @brief 构造处理器。
     * @param behavior 应答行为（默认立即允许）
     */
    explicit FakeApprovalHandler(Behavior behavior = Behavior::Approve);

    /// 析构（不持有 reply 所有权）
    ~FakeApprovalHandler() override = default;

    /**
     * @brief 设置应答行为（同一用例内可切换，便于"先拒绝后允许"类场景）。
     * @param behavior 目标行为
     */
    void setBehavior(Behavior behavior);

    /// @copydoc axon::ToolApprovalHandler::requestApproval(const ToolCallInfo &, ToolApprovalReply *)
    void requestApproval(const ToolCallInfo &call, ToolApprovalReply *reply) override;

    /**
     * @brief 收到确认请求的次数。
     * @return 次数
     */
    int requestCount() const;

    /**
     * @brief 最近一次的调用信息。
     * @return 值副本（ToolCallInfo 可跨线程按值传递）
     */
    ToolCallInfo lastCall() const;

    /**
     * @brief 最近一次 requestApproval 所在的线程。
     * @return 线程指针；尚未收到请求时为 nullptr
     */
    QThread *requestThread() const;

    /**
     * @brief 最近一次 reply 是否已被库释放（deleteLater 已生效）。
     * @return true 表示观察对象已析构；false 表示仍存活或从未收到请求
     * @note 依据 03 §5.5.2：reply 的内部实现是 QObject 且由库 deleteLater；
     *       本假件用 dynamic_cast 得到 QObject* 后以 QPointer 观察析构。
     */
    bool replyDestroyed() const;

    /**
     * @brief 最近一次 reply 对应的 QObject 指针（仅测试断言用，可为 nullptr）。
     * @return QObject 指针；reply 已释放或实现不是 QObject 时返回 nullptr
     */
    QObject *lastReplyObject() const;

    /**
     * @brief 模拟"宿主稍后应答"：对最近一次 reply 补发一次 complete。
     * @param approved 是否允许
     * @return true 表示已发出；false 表示 reply 已释放（迟到应答无对象可调，用例据此收尾）
     * @note 取消后同步调用本方法可确定性复现"终态已定、应答迟到"的时序：
     *       Request::cancel() 同步置位取消标志，deleteLater 尚未处理，reply 仍存活。
     */
    bool completeStored(bool approved);

private:
    Behavior m_behavior;                 ///< 应答行为
    int m_requestCount = 0;              ///< 收到请求的次数
    ToolCallInfo m_lastCall;             ///< 最近一次调用信息
    QThread *m_pRequestThread = nullptr; ///< 最近一次回调所在线程
    ToolApprovalReply *m_pStoredReply = nullptr; ///< 最近一次 reply（不 delete，仅借用）
    QPointer<QObject> m_pReplyObject;    ///< 同一对象的 QObject 视图（用于观察释放）
    bool m_replyObjectKnown = false;     ///< reply 是否真的是 QObject（决定 replyDestroyed() 可不可信）
};

} // namespace testing
} // namespace axon

#endif // AXON_TESTS_FAKE_FAKEAPPROVALHANDLER_H
