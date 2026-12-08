/**
 * @file   FakeApprovalHandler.cpp
 * @brief  测试假件 FakeApprovalHandler 的实现（仅测试用，不进入库目标）。
 *
 * 设计依据：03 分册 §5.5.2、04 分册 §8.3 A-16。
 */
#include "FakeApprovalHandler.h"

#include <QtCore/QThread>

namespace axon {
namespace testing {

FakeApprovalHandler::FakeApprovalHandler(Behavior behavior)
    : m_behavior(behavior)
{
}

void FakeApprovalHandler::setBehavior(Behavior behavior)
{
    m_behavior = behavior;
}

void FakeApprovalHandler::requestApproval(const ToolCallInfo &call, ToolApprovalReply *reply)
{
    // 记录调用现场：次数、载荷、线程（用例据此断言 Client 线程与载荷正确性）
    ++m_requestCount;
    m_lastCall = call;
    m_pRequestThread = QThread::currentThread();
    m_pStoredReply = reply;

    // reply 的内部实现是 QObject（03 §5.5.2），这里取它的 QObject 视图用于观察 deleteLater；
    // 若实现违反契约（不是 QObject），m_pReplyObject 为空，replyDestroyed() 恒为 false，
    // 相应用例会失败并提示契约偏差，而不是静默通过。
    QObject *pReplyObject = dynamic_cast<QObject *>(reply);
    m_pReplyObject = QPointer<QObject>(pReplyObject);
    m_replyObjectKnown = (nullptr != pReplyObject);

    if (nullptr == reply)
    {
        // 库传空指针属于契约违例；保留记录让用例失败，不在这里断言（假件不 throw）
        return;
    }

    if (Behavior::Approve == m_behavior)
    {
        reply->complete(true);
        return;
    }
    if (Behavior::Reject == m_behavior)
    {
        reply->complete(false);
        return;
    }
    if (Behavior::ApproveTwice == m_behavior)
    {
        // 第二次 complete 必须被库忽略（03 §5.5.2 "只接受一次"），否则会出现重复执行/重复释放
        reply->complete(true);
        reply->complete(true);
        return;
    }
    // Behavior::NoReply：不调用 complete，交由库的 confirmationTimeoutMs 兜底
}

int FakeApprovalHandler::requestCount() const
{
    return m_requestCount;
}

ToolCallInfo FakeApprovalHandler::lastCall() const
{
    return m_lastCall;
}

QThread *FakeApprovalHandler::requestThread() const
{
    return m_pRequestThread;
}

bool FakeApprovalHandler::replyDestroyed() const
{
    if ((nullptr == m_pStoredReply) || (false == m_replyObjectKnown))
    {
        // 从未收到请求，或 reply 实现不是 QObject（契约违例）——不能据此判定"已释放"
        return false;
    }
    return m_pReplyObject.isNull();
}

QObject *FakeApprovalHandler::lastReplyObject() const
{
    return m_pReplyObject.data();
}

bool FakeApprovalHandler::completeStored(bool approved)
{
    if (true == m_pReplyObject.isNull())
    {
        // 已释放：迟到应答无对象可调（库的 deleteLater 已生效）
        return false;
    }
    m_pStoredReply->complete(approved);
    return true;
}

} // namespace testing
} // namespace axon
