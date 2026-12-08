/**
 * @file   Session_p.h
 * @brief  Session 的私有实现（impl）声明（阶段 2 仅占位，阶段 4 补齐业务字段）。
 *
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 * 命名遵循 R-13：私有头统一后缀 `_p.h`。
 */
#ifndef AXON_SESSION_P_H
#define AXON_SESSION_P_H

#include <Axon/Session.h>

namespace axon {

/*!
 * @brief Session 的私有实现：阶段 2 只保留公开对象指针。
 *
 * 线程：非 QObject，无独立线程亲和；所有访问都发生在 Client 线程。
 * 生命周期：由 Client 独占持有（Session 的父对象为 Client），
 *           析构在 src/core/Session.cpp 定义。
 */
class SessionPrivate
{
public:
    Q_DECLARE_PUBLIC(Session)

    /*!
     * @brief 构造私有实现。
     * @param[in] qPtr 对应的公开对象（非拥有）。
     */
    explicit SessionPrivate(Session *qPtr);

    /// 析构（在 .cpp 定义；阶段 4 增加在途 Request 的取消与清理）
    ~SessionPrivate();

private:
    Q_DISABLE_COPY(SessionPrivate)

    Session *const q_ptr;  ///< 公开对象（非拥有；q_func() 由 Q_DECLARE_PUBLIC 生成）

    // TODO(阶段 4)：消息历史（QList<ChatMessage>）、在途 Request 列表、
    // 会话 ID、配置快照等私有成员。
};

} // namespace axon

#endif // AXON_SESSION_P_H
