/**
 * @file   Session.h
 * @brief  会话门面：消息历史与请求发起（阶段 2 接口骨架）。
 *
 * 设计依据：docs/design_zh.md §3.5/§3.7、04 分册、AGENTS.md。
 * 公开头约束：只 include QtCore；不出现网络/进程/界面类型。
 */
#ifndef AXON_SESSION_H
#define AXON_SESSION_H

#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>

#include <Axon/Export.h>
#include <Axon/Request.h>
#include <Axon/Types.h>

namespace axon {

class Client;          ///< 所属客户端（Client.h）
class SessionPrivate;  ///< 私有实现（impl），定义在 src/core/private/Session_p.h

/*!
 * @brief 一轮对话的会话：持有消息历史并创建 Request。
 *
 * 线程亲和：由 Client::createSession 在 Client 线程创建，之后所有方法只能在
 * Client 线程调用；跨线程请先回投到 Client 线程（库不静默排队）。
 *
 * 所有权：默认父对象为 Client，随 Client 释放；使用方不应 delete Session。
 * 会话删除会取消其下所有在途 Request（静默取消，不再发射业务信号）。
 *
 * 与 Request 的关系：send() 创建的 Request 默认父对象为 this；Request 终态后
 * 库自动 deleteLater()，使用方持有的裸指针仅在终态前有效。
 */
class AXON_EXPORT Session : public QObject
{
    Q_OBJECT
    Q_DECLARE_PRIVATE(Session)
    Q_DISABLE_COPY(Session)

public:
    /*!
     * @brief 会话唯一标识。
     * @return 会话 ID（同一 Client 内唯一，用于日志关联）；销毁前保持稳定。
     */
    QString id() const;

    /*!
     * @brief 当前消息历史（值拷贝，便于宿主序列化/回放）。
     * @return 消息列表副本；不包含尚未完成的 Request 的中间增量。
     */
    QList<ChatMessage> messages() const;

    /*!
     * @brief 整体替换消息历史（回放/导入历史会话）。
     * @param[in] messages 新消息列表；库做值拷贝。
     * @note 不取消在途请求；需要时先调用 cancelAll()。
     */
    void setMessages(const QList<ChatMessage> &messages);

    /*!
     * @brief 追加一条 system 提示词到历史末尾。
     * @param[in] text 提示词正文；空串忽略并记 debug 日志。
     * @note 不取消在途请求；新一轮请求组装时生效。
     */
    void appendSystemPrompt(const QString &text);

    /*!
     * @brief 清空消息历史。
     * @note 不取消在途请求；需要时先调用 cancelAll()。
     */
    void clear();

    /*!
     * @brief 发起一轮请求（用户文本重载）。
     * @param[in] userText 用户文本；空串视为非法参数，返回 nullptr。
     * @param[in] options  请求级选项（默认值见 RequestOptions）。
     * @return 新 Request（父对象为 this；终态后自动 deleteLater()）；
     *         线程误用/参数非法时返回 nullptr（Debug 断言，Release 记 warning）。
     * @note Request 的 8 个信号见 Request.h；started 经事件队列投递（R-6），
     *       send() 返回后立即 connect 不会丢。
     */
    Request *send(const QString &userText, const RequestOptions &options = RequestOptions());

    /*!
     * @brief 发起一轮请求（消息重载，可携带 tool 消息/历史）。
     * @param[in] message 待发送消息（角色与内容由调用方组装）。
     * @param[in] options 请求级选项（默认值见 RequestOptions）。
     * @return 新 Request（父对象为 this；终态后自动 deleteLater()）；失败返回 nullptr。
     */
    Request *send(const ChatMessage &message, const RequestOptions &options = RequestOptions());

    /*!
     * @brief 取消本会话所有在途请求（逐个走 Request::cancel()，终态为 cancelled）。
     * @note 取消是异步的（同步置位、异步中断）；不要在信号槽中等待终态。
     */
    void cancelAll();

    /*!
     * @brief 析构会话：静默取消其下所有在途 Request（不再发射业务信号）。
     * @note pimpl 析构在 .cpp 定义（QScopedPointer 需要完整类型，R-13）；
     *       使用方不应 delete Session，交给父对象（默认 Client）释放。
     */
    ~Session() override;

private:
    /*!
     * @brief 私有构造：只允许 Client::createSession 创建。
     * @param[in] parent QObject 父对象（默认 Client）。
     */
    explicit Session(QObject *parent);

    friend class Client;  ///< 仅 Client 可创建 Session（friend 声明）

    QScopedPointer<SessionPrivate> d_ptr;  ///< 私有实现指针（独占所有权，pimpl）
};

} // namespace axon

#endif // AXON_SESSION_H
