/**
 * @file   ThreadCheck.h
 * @brief  线程亲和（thread affinity）检查器（私有）：记录归属线程、判定当前线程。
 *
 * 设计依据：04 分册 §3.8（亲和自检与事件循环检测）、AGENTS.md §4「异步生命周期」。
 *
 * 用法（Release 语义）：调用点先 `checkCurrentThread()` 判定，不在归属线程时记 warning、
 * 把误用转成 `ConfigInvalid` 再返回（R-7）：
 *
 * @code
 * if (false == d->threadCheck.checkCurrentThread("Client::registerTool")) {
 *     d->log.warning(QString("axon.client"), QString("跨线程调用 registerTool，已拒绝"));
 *     if (nullptr != error) {
 *         *error = internal::makeThreadMisuseError(QString("Client::registerTool"));
 *     }
 *     return false;
 * }
 * @endcode
 *
 * Debug 构建下 `checkCurrentThread()` 直接断言（暴露误用）；Release 构建下 `Q_ASSERT_X` 被裁掉，
 * 只返回 false，由调用方转 `ConfigInvalid`（不静默、不排队）。
 *
 * 本类**不打印**任何日志、不含密钥、不解引用外部对象：一次误用只记一条日志，
 * 由知道模块与调用点的调用方输出（04 分册 §6.3）。
 */
#ifndef AXON_THREADCHECK_H
#define AXON_THREADCHECK_H

#include <QtCore/QString>
#include <QtCore/QThread>

#include <Axon/Error.h>

namespace axon {
namespace internal {

/**
 * @brief 线程亲和检查器：值语义，记录归属线程（非拥有指针）。
 *
 * 对象可拷贝、可跨线程按值传递：只保存线程指针做比较，不解引用，
 * 因此即使归属线程已销毁，比较本身也不会崩溃（结果只是不匹配）。
 */
class ThreadCheck
{
public:
    /// 以构造它的线程为归属线程（Client/Request 的常见用法）。
    ThreadCheck();

    /**
     * @brief 以指定线程为归属线程（如 Request 复用 Client 的线程）。
     * @param pOwnerThread 归属线程；**不得为空**，本类不接管所有权
     */
    explicit ThreadCheck(QThread *pOwnerThread);

    /**
     * @brief 归属线程。
     * @return 构造时记录的线程指针（非拥有；仅用于指针比较，不得解引用已销毁的线程）
     */
    QThread *ownerThread() const;

    /**
     * @brief 当前线程是否就是归属线程。
     * @return true 匹配；false 跨线程
     */
    bool isCurrentThread() const;

    /**
     * @brief 亲和检查：Debug 构建断言，Release 构建只返回结果。
     * @param pWhere 调用点标识（如 `"Client::registerTool"`），只用于断言信息，可为 nullptr
     * @return true 在归属线程；false 跨线程（调用方应记 warning 并转 `ConfigInvalid`）
     */
    bool checkCurrentThread(const char *pWhere) const;

    /**
     * @brief 当前线程是否有 Qt 事件循环（04 分册 §3.8）。
     * @return true 有事件循环；false 没有（`Client::create` 需据此返回 nullptr + `ConfigInvalid`）
     */
    static bool hasEventLoop();

private:
    QThread *m_pOwnerThread;  ///< 归属线程（非拥有；只做指针比较）
};

/**
 * @brief 构造线程误用的标准错误（Release 语义）。
 * @param where 调用点标识（如 `"Client::registerTool"`）；为空时消息里省略该段
 * @return `ConfigInvalid` 错误值对象；`message` 为中文、已脱敏、不含线程名与密钥
 */
Error makeThreadMisuseError(const QString &where);

} // namespace internal
} // namespace axon

#endif // AXON_THREADCHECK_H
