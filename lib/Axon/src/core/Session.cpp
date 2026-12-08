/**
 * @file   Session.cpp
 * @brief  Session 与 SessionPrivate 的实现：消息历史、请求创建与在途请求取消。
 *
 * 设计依据：docs/design_zh.md §3.5/§3.7、04 分册 §3.6（析构顺序）、§2.5（发射顺序）、
 *           03 分册 §7.6（取消不产生 tool 消息），以及
 *           `lib/Tests/tst_approval.cpp`（t25 `cancelAll`）与 `lib/Tests/tst_request_state.cpp`
 *           （a11 工具回填后的第二轮）的契约。
 *
 * 覆盖用例 ↔ 实现点：
 * - `t25_cancelAll_marksToolCancelled` → `cancelAllRequests()` 逐个走 `Request::cancel()`；
 * - `a11_toolEvents_emittedOnClientThread` → `send()` 把用户消息写进历史后由 `Request`
 *   组装请求（工具回填后的后续往返不重复追加用户消息）；
 * - `t01/t02` → `send()` 不改变工具可用集合，只透传 `RequestOptions`。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <Axon/Session.h>

#include <QtCore/QThread>
#include <QtCore/QUuid>

#include "private/Client_p.h"
#include "private/Request_p.h"
#include "private/Session_p.h"

namespace axon {

namespace {

/// 日志模块名（04 分册 §6.4）
const char *const kModule = "axon.session";

/**
 * @brief 尽力记一条 Session 级 warning（Client 已拆除或未绑定时静默：没有可用日志器）。
 * @param[in] pSession Session 私有实现（非拥有，可为 nullptr）
 * @param[in] message  中文描述（已脱敏）
 */
void logSessionWarning(SessionPrivate *pSession, const QString &message)
{
    if (nullptr == pSession)
    {
        return;
    }
    Client *pClient = pSession->client();
    if (nullptr == pClient)
    {
        return;
    }
    ClientPrivate *pServices = ClientPrivate::of(pClient);
    if (nullptr == pServices)
    {
        return;
    }
    pServices->log().warning(QString(kModule), message);
}

} // namespace

// ============================================================================
// Session 公开接口
// ============================================================================

Session::Session(QObject *pParent)
    : QObject(pParent)
    , d_ptr(new SessionPrivate(this))
{
}

Session::~Session()
{
    // 显式拆除子请求：它们的私有实现引用本会话的历史与本 Client 的服务
    // （04 分册 §3.6 铁律 1：父对象在自身 d_ptr 销毁前删除子对象）
    d_ptr->cancelAllSilently();
    const QList<Request *> requests = findChildren<Request *>();
    for (int index = 0; index < requests.size(); ++index)
    {
        delete requests.at(index);
    }
}

QString Session::id() const
{
    return d_ptr->id();
}

QList<ChatMessage> Session::messages() const
{
    return d_ptr->conversation().messages();
}

void Session::setMessages(const QList<ChatMessage> &messages)
{
    d_ptr->conversation().setMessages(messages);
}

void Session::appendSystemPrompt(const QString &text)
{
    if (true == text.isEmpty())
    {
        // 空提示词忽略（Session.h 契约）；有 Client 时记 debug 便于排查
        Client *pClient = d_ptr->client();
        if (nullptr != pClient)
        {
            ClientPrivate *pServices = ClientPrivate::of(pClient);
            if (nullptr != pServices)
            {
                pServices->log().debug(QString(kModule), QString("空的 system 提示词已忽略"));
            }
        }
        return;
    }
    d_ptr->conversation().appendSystemPrompt(text);
}

void Session::clear()
{
    d_ptr->conversation().clear();
}

void Session::cancelAll()
{
    d_ptr->cancelAllRequests();
}

Request *Session::send(const QString &userText, const RequestOptions &options)
{
    try
    {
        if (true == userText.isEmpty())
        {
            Client *pClient = d_ptr->client();
            if (nullptr != pClient)
            {
                ClientPrivate *pServices = ClientPrivate::of(pClient);
                if (nullptr != pServices)
                {
                    pServices->log().warning(QString(kModule),
                                             QString("send() 的用户文本为空，已拒绝"));
                }
            }
            return nullptr;
        }

        ChatMessage message;
        message.role = MessageRole::User;
        message.content = userText;
        return send(message, options);
    }
    catch (...)
    {
        // 公共边界异常收口（04 分册 §6.2）：保持既有失败语义，不向调用方抛出
        logSessionWarning(d_ptr.data(),
                          QString("send() 发生内部异常，已返回空（不向调用方抛出）"));
        return nullptr;
    }
}

Request *Session::send(const ChatMessage &message, const RequestOptions &options)
{
    try
    {
        // 线程亲和：Session 与 Client 同线程（R-7）
        internal::ThreadCheck threadCheck(thread());
        if (false == threadCheck.checkCurrentThread("Session::send"))
        {
            Client *pClient = d_ptr->client();
            if (nullptr != pClient)
            {
                ClientPrivate *pServices = ClientPrivate::of(pClient);
                if (nullptr != pServices)
                {
                    pServices->log().warning(QString(kModule),
                                             QString("跨线程调用 send()，已拒绝（R-7）"));
                }
            }
            return nullptr;
        }

        Client *pClient = d_ptr->client();
        if (nullptr == pClient)
        {
            return nullptr;
        }
        ClientPrivate *pServices = ClientPrivate::of(pClient);
        if (nullptr == pServices)
        {
            return nullptr;
        }
        if (true == pServices->isShuttingDown())
        {
            pServices->log().warning(QString(kModule), QString("Client 正在关闭，拒绝新建请求"));
            return nullptr;
        }

        // 历史先落地：Request 在事件队列下一轮才组装请求（R-6），此时历史已就绪
        d_ptr->conversation().appendMessage(message);

        Request *pRequest = new Request(this);
        pRequest->d_ptr->setup(pServices->config(), pServices->provider(),
                               &d_ptr->conversation(), pServices->toolRegistry(),
                               pServices->toolPool(), pServices->approvalHandler(),
                               d_ptr->nextGeneration());
        d_ptr->trackRequest(pRequest);
        pRequest->d_ptr->begin(options);
        return pRequest;
    }
    catch (...)
    {
        // 公共边界异常收口（04 分册 §6.2）：保持既有失败语义，不向调用方抛出
        logSessionWarning(d_ptr.data(),
                          QString("send() 发生内部异常，已返回空（不向调用方抛出）"));
        return nullptr;
    }
}

// ============================================================================
// SessionPrivate
// ============================================================================

SessionPrivate::SessionPrivate(Session *qPtr)
    : q_ptr(qPtr)
    , m_id(QString("ses-") + QUuid::createUuid().toString(QUuid::WithoutBraces))
{
}

SessionPrivate::~SessionPrivate()
{
    // 请求由 Session 的析构函数显式删除；这里只清弱引用列表
    m_requests.clear();
}

void SessionPrivate::setClient(Client *pClient)
{
    m_pClient = pClient;
}

Client *SessionPrivate::client() const
{
    return m_pClient;
}

Conversation &SessionPrivate::conversation()
{
    return m_conversation;
}

QString SessionPrivate::id() const
{
    return m_id;
}

quint64 SessionPrivate::nextGeneration()
{
    ++m_requestCounter;
    return m_requestCounter;
}

void SessionPrivate::trackRequest(Request *pRequest)
{
    m_requests.append(QPointer<Request>(pRequest));
    // 顺手清理已销毁的弱引用，避免列表无限增长
    for (int index = m_requests.size() - 1; index >= 0; --index)
    {
        if (true == m_requests.at(index).isNull())
        {
            m_requests.removeAt(index);
        }
    }
}

void SessionPrivate::cancelAllRequests()
{
    for (int index = 0; index < m_requests.size(); ++index)
    {
        Request *pRequest = m_requests.at(index).data();
        if (nullptr == pRequest)
        {
            continue;
        }
        if (true == pRequest->isActive())
        {
            // 取消是异步的（同步置位、异步中断），这里不等待终态
            pRequest->cancel();
        }
    }
}

void SessionPrivate::cancelAllSilently()
{
    // 析构路径：请求对象由 Session 的析构函数统一 delete（Request 析构会静默取消、不发信号），
    // 这里只清弱引用登记，避免列表在析构期间还持有已释放对象的引用。
    m_requests.clear();
}

} // namespace axon
