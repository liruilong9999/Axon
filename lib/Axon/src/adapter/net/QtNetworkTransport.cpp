/**
 * @file   QtNetworkTransport.cpp
 * @brief  `QtNetworkTransport` 实现：QNetworkAccessManager → `IHttpSink` 回调的桥。
 *
 * 设计依据：02 分册 §3.1 / §7.2 / §7.3 / §8.2。
 *
 * 投递顺序（每个请求）：`onHeaders` 一次 → `onData` 零到多次 → `onFinished` 一次。
 * 关键实现点：
 * 1. `metaDataChanged` 可能多次触发，用 `Pending::headersSent` 收敛成一次；
 * 2. 每个回调前先把需要的指针/状态复制成本地副本，回调后不再解引用 `QHash` 迭代器
 *    ——sink 可能重入（例如收到 `data: [DONE]` 后立刻 `abort`）；
 * 3. 连接超时由本类计时（Qt 5.12 没有 `QNetworkRequest::setTransferTimeout`），
 *    收到响应头即停表；超时按 `TimeoutError` 结束，由适配器映射 `detail=connect`；
 * 4. 不跟随重定向：`Authorization` 不会被转发到跳转后的主机（02 §3.1 安全要求）。
 *
 * 未编译验证（仓库无 C++/Qt 套件）。
 */
#include "QtNetworkTransport.h"

#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

namespace axon {

QtNetworkTransport::QtNetworkTransport(int connectTimeoutMs, QObject *pParent)
    : QObject(pParent)
    , m_connectTimeoutMs((0 < connectTimeoutMs) ? connectTimeoutMs : 0)
    , m_nextId(1)
{
}

QtNetworkTransport::~QtNetworkTransport()
{
    // 析构时先摘掉 sink，再逐个释放：保证不会有任何回调打到半析构对象上
    const QList<quint64> ids = m_pending.keys();
    for (int index = 0; index < ids.size(); ++index) {
        QHash<quint64, Pending>::iterator it = m_pending.find(ids.at(index));
        if (it != m_pending.end()) {
            it.value().pSink = nullptr;
        }
        drop(ids.at(index));
    }
    m_pending.clear();
}

quint64 QtNetworkTransport::post(const HttpRequestSpec &spec, IHttpSink *pSink)
{
    if (nullptr == pSink) {
        return 0;
    }
    if (false == spec.url.isValid()) {
        return 0;
    }

    QNetworkRequest request(spec.url);
    // 头由协议适配器决定（Content-Type / Accept / Authorization / User-Agent），这里原样设置
    QMap<QString, QString>::const_iterator headerIt = spec.headers.constBegin();
    for (; headerIt != spec.headers.constEnd(); ++headerIt) {
        request.setRawHeader(headerIt.key().toUtf8(), headerIt.value().toUtf8());
    }
    // 显式指定重定向策略（不依赖 Qt 默认值）：不跟随，避免密钥被跨主机转发（02 §3.1）
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::ManualRedirectPolicy);

    QNetworkReply *pReply = m_manager.post(request, spec.body);
    if (nullptr == pReply) {
        return 0;
    }

    const quint64 id = m_nextId;
    ++m_nextId;

    Pending pending;
    pending.pReply = pReply;
    pending.pSink = pSink;
    m_pending.insert(id, pending);

    // 响应头：可能多次触发，sendHeaders 内部收敛为一次
    connect(pReply, &QNetworkReply::metaDataChanged, this, [this, id]() {
        this->sendHeaders(id);
    });

    // 响应体：先确保头已上报，再投递本次新增字节；回调后不再解引用迭代器
    connect(pReply, &QNetworkReply::readyRead, this, [this, id]() {
        this->sendHeaders(id);
        QHash<quint64, Pending>::iterator it = m_pending.find(id);
        if (it == m_pending.end()) {
            return;
        }
        QNetworkReply *pCurrent = it.value().pReply;
        IHttpSink *pCurrentSink = it.value().pSink;
        if (nullptr == pCurrent || nullptr == pCurrentSink) {
            return;
        }
        const QByteArray chunk = pCurrent->readAll();
        if (true == chunk.isEmpty()) {
            return;
        }
        pCurrentSink->onData(chunk);
    });

    // 结束：把剩余字节投递完，再按网络错误码收尾（0 = 正常）
    connect(pReply, &QNetworkReply::finished, this, [this, id]() {
        this->sendHeaders(id);
        QHash<quint64, Pending>::iterator it = m_pending.find(id);
        if (it == m_pending.end()) {
            return;
        }
        QNetworkReply *pCurrent = it.value().pReply;
        IHttpSink *pCurrentSink = it.value().pSink;
        // 先摘掉回调目标：下面回调里可能重入 abort()，重入后不得再走一次收尾
        it.value().pSink = nullptr;

        const QByteArray rest = (nullptr != pCurrent) ? pCurrent->readAll() : QByteArray();
        int networkError = 0;
        if (nullptr != pCurrent && QNetworkReply::NoError != pCurrent->error()) {
            networkError = static_cast<int>(pCurrent->error());
        }
        if (false == rest.isEmpty() && nullptr != pCurrentSink) {
            pCurrentSink->onData(rest);
        }
        this->drop(id);
        if (nullptr != pCurrentSink) {
            pCurrentSink->onFinished(networkError);
        }
    });

    // TCP 级前置守卫（不替代适配器的"到响应头"计时，t54 裁决）：适配器用同一 connectTimeoutMs
    // 在 sendChat() 内先于 post() 起表，命中后 abort() 会把本定时器一起拆掉；这里只兜住
    // "连响应头都没有"的情况（例如自定义 LlmProvider 未起表时），避免请求永久悬挂。
    if (0 < m_connectTimeoutMs) {
        QTimer *pTimer = new QTimer(this);
        pTimer->setSingleShot(true);
        connect(pTimer, &QTimer::timeout, this, [this, id]() {
            this->onConnectTimeout(id);
        });
        QHash<quint64, Pending>::iterator timerIt = m_pending.find(id);
        if (timerIt != m_pending.end()) {
            timerIt.value().pConnectTimer = pTimer;
        }
        pTimer->start(m_connectTimeoutMs);
    }

    return id;
}

void QtNetworkTransport::abort(quint64 id)
{
    // 先摘 sink：中止之后不得再回调（假件同口径，02 §2.3）
    QHash<quint64, Pending>::iterator it = m_pending.find(id);
    if (it != m_pending.end()) {
        it.value().pSink = nullptr;
    }
    drop(id);
}

void QtNetworkTransport::sendHeaders(quint64 id)
{
    QHash<quint64, Pending>::iterator it = m_pending.find(id);
    if (it == m_pending.end()) {
        return;
    }
    if (true == it.value().headersSent) {
        return;
    }
    it.value().headersSent = true;

    // 响应头已到：连接超时到此为止（停表并释放，后续由适配器的空闲/总时长超时接管）
    QTimer *pTimer = it.value().pConnectTimer;
    it.value().pConnectTimer = nullptr;
    if (nullptr != pTimer) {
        pTimer->stop();
        pTimer->deleteLater();
    }

    QNetworkReply *pCurrent = it.value().pReply;
    IHttpSink *pCurrentSink = it.value().pSink;
    if (nullptr == pCurrent || nullptr == pCurrentSink) {
        return;
    }

    // 先取本地副本再回调：sink 可能重入（abort / 再发请求）导致 QHash 重哈希
    const int status = pCurrent->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const QList<QNetworkReply::RawHeaderPair> pairs = pCurrent->rawHeaderPairs();
    QMap<QString, QString> headers;
    for (int index = 0; index < pairs.size(); ++index) {
        headers.insert(QString::fromUtf8(pairs.at(index).first),
                       QString::fromUtf8(pairs.at(index).second));
    }
    pCurrentSink->onHeaders(status, headers);
}

void QtNetworkTransport::onConnectTimeout(quint64 id)
{
    QHash<quint64, Pending>::iterator it = m_pending.find(id);
    if (it == m_pending.end()) {
        return;
    }
    if (true == it.value().headersSent) {
        return;
    }

    IHttpSink *pCurrentSink = it.value().pSink;
    it.value().pSink = nullptr;
    drop(id);
    if (nullptr != pCurrentSink) {
        // 4 = QNetworkReply::TimeoutError（端口用 int 表达，避免把 QtNetwork 类型带出去）
        pCurrentSink->onFinished(static_cast<int>(QNetworkReply::TimeoutError));
    }
}

void QtNetworkTransport::drop(quint64 id)
{
    QHash<quint64, Pending>::iterator it = m_pending.find(id);
    if (it == m_pending.end()) {
        return;
    }

    QNetworkReply *pReply = it.value().pReply;
    QTimer *pTimer = it.value().pConnectTimer;
    it.value().pReply = nullptr;
    it.value().pSink = nullptr;
    it.value().pConnectTimer = nullptr;
    m_pending.erase(it);

    if (nullptr != pTimer) {
        pTimer->stop();
        pTimer->deleteLater();
    }
    if (nullptr != pReply) {
        // 先断开本对象的所有连接，再中止并延迟销毁：abort 触发的 finished 不会再回调
        pReply->disconnect(this);
        pReply->abort();
        pReply->deleteLater();
    }
}

} // namespace axon
