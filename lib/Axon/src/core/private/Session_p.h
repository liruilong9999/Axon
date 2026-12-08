/**
 * @file   Session_p.h
 * @brief  Session 的私有实现（impl）：消息历史、在途请求与装配依赖。
 *
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 * 命名遵循 R-13：私有头统一后缀 `_p.h`。
 *
 * 线程：非 QObject，无独立线程亲和；所有访问都发生在 Client 线程（R-7）。
 * 生命周期：由 Session 独占持有（QScopedPointer）；Session 的父对象默认是 Client，
 *           析构在 src/core/Session.cpp 定义。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_SESSION_P_H
#define AXON_SESSION_P_H

#include <QtCore/QList>
#include <QtCore/QPointer>
#include <QtCore/QString>

#include <Axon/Session.h>
#include <Axon/Types.h>

#include "Conversation.h"

namespace axon {

class Client;
class Request;

/**
 * @brief Session 的私有实现：历史 + 装配依赖 + 在途请求登记。
 */
class SessionPrivate
{
public:
    Q_DECLARE_PUBLIC(Session)

    /**
     * @brief 构造私有实现。
     * @param[in] qPtr 对应的公开对象（非拥有）
     */
    explicit SessionPrivate(Session *qPtr);

    /// 析构：静默取消在途请求（不再发射业务信号，04 分册 §3.6）
    ~SessionPrivate();

    /**
     * @brief 绑定所属 Client（由 `Client::createSession` 注入，private 访问靠 friend）。
     * @param[in] pClient 所属客户端（非拥有；生命周期长于本会话）
     */
    void setClient(Client *pClient);

    /**
     * @brief 所属客户端。
     * @return 客户端指针；未注入时为 nullptr
     */
    Client *client() const;

    /**
     * @brief 消息历史。
     * @return 历史引用（只在 Client 线程访问）
     */
    Conversation &conversation();

    /**
     * @brief 登记一个在途请求。
     * @param[in] pRequest 请求对象（非拥有；终态后自动 deleteLater）
     */
    void trackRequest(Request *pRequest);

    /**
     * @brief 取消本会话所有在途请求（逐个走 `Request::cancel()`；不等待终态）。
     */
    void cancelAllRequests();

    /**
     * @brief 清空在途请求登记（析构路径：请求由 `~Session` 统一删除，不发射业务信号）。
     */
    void cancelAllSilently();

    /**
     * @brief 生成下一个请求序号（同一 Client 内递增，用于生成请求 ID）。
     * @return 序号（从 1 开始）
     */
    quint64 nextGeneration();

    /**
     * @brief 生成并返回会话 ID（创建时生成一次，销毁前稳定）。
     * @return 会话 ID
     */
    QString id() const;

private:
    Q_DISABLE_COPY(SessionPrivate)

    Session *const q_ptr;             ///< 公开对象（非拥有）
    Client *m_pClient = nullptr;      ///< 所属客户端（非拥有）
    Conversation m_conversation;      ///< 消息历史（唯一真相）
    QList<QPointer<Request> > m_requests;  ///< 在途请求（弱引用，终态后自动移除）
    QString m_id;                     ///< 会话 ID
    quint64 m_requestCounter = 0;     ///< 请求序号（生成请求 ID 用）
};

} // namespace axon

#endif // AXON_SESSION_P_H
