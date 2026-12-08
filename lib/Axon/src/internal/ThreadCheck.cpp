/**
 * @file   ThreadCheck.cpp
 * @brief  线程亲和检查器实现：归属线程记录、当前线程判定、Debug 断言与事件循环检测。
 *
 * 设计依据：04 分册 §3.8、AGENTS.md §4「异步生命周期」。
 * 本文件不打印日志、不读取配置、不访问 I/O。
 */
#include "ThreadCheck.h"

#include <QtCore/QAbstractEventDispatcher>
#include <QtCore/QThread>
#include <QtCore/QtGlobal>

namespace axon {
namespace internal {

ThreadCheck::ThreadCheck()
    : m_pOwnerThread(QThread::currentThread())
{
}

ThreadCheck::ThreadCheck(QThread *pOwnerThread)
    : m_pOwnerThread(pOwnerThread)
{
}

QThread *ThreadCheck::ownerThread() const
{
    return m_pOwnerThread;
}

bool ThreadCheck::isCurrentThread() const
{
    return m_pOwnerThread == QThread::currentThread();
}

bool ThreadCheck::checkCurrentThread(const char *pWhere) const
{
    const char *pWhereText = (nullptr == pWhere) ? "axon" : pWhere;  ///< 断言用的调用点标识
    const bool matched = isCurrentThread();                          ///< 当前线程是否匹配

    // Debug：断言直接暴露误用；Release：Q_ASSERT_X 被裁掉，调用方按返回值转 ConfigInvalid
    Q_ASSERT_X(matched, pWhereText, "跨线程调用：Axon 对象只能在所属线程使用");
    // Release 构建下 pWhereText 只被上一条宏使用（宏被裁掉），显式标记避免未使用告警
    Q_UNUSED(pWhereText);

    return matched;
}

bool ThreadCheck::hasEventLoop()
{
    return nullptr != QAbstractEventDispatcher::instance(QThread::currentThread());
}

Error makeThreadMisuseError(const QString &where)
{
    Error error;  ///< 对外返回的线程误用错误（ConfigInvalid）
    error.code = ErrorCode::ConfigInvalid;
    // 调用点为空时不拼接空参数，避免出现 "跨线程调用 ：" 这类别扭消息
    if (true == where.isEmpty()) {
        error.message = QString("跨线程调用：Axon 对象只能在所属线程使用");
    } else {
        error.message = QString("跨线程调用 ") + where + QString("：Axon 对象只能在所属线程使用");
    }
    return error;
}

} // namespace internal
} // namespace axon
