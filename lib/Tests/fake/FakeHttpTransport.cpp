/**
 * @file   FakeHttpTransport.cpp
 * @brief  假传输实现：用 `QTimer(0)` 逐步投递脚本化响应（头 → 数据块 → 结束 / 网络错误）。
 *
 * 依据：02 分册 §8.2。**阶段 4 落地**：依赖内部端口头 `src/adapter/net/IHttpTransport.h`，
 * 阶段 3 只落测试代码、不编译。
 *
 * 投递顺序（每个请求）：
 * 1. `onHeaders(status, headers)`；
 * 2. 逐块 `onData(chunk)`（一块一个事件循环轮次，保证顺序且不阻塞）；
 * 3. `onFinished(networkError)`；`finishAfterChunks == false` 时停在第 2 步之后（静默）。
 *
 * 重入注意：sink 回调可能触发被测方再次 `post()`（插入 `m_deliveries` 可能导致 QHash 重哈希），
 * 因此每个分支都**先改状态、取出局部副本，再回调**，回调后不再解引用 `Delivery` 引用。
 */
#include "FakeHttpTransport.h"

namespace axon {
namespace testing {

FakeHttpTransport::FakeHttpTransport(QObject *pParent)
    : QObject(pParent)
{
    // 单次触发、间隔 0：每轮事件循环只投递一步，顺序确定且不阻塞
    m_timer.setSingleShot(true);
    m_timer.setInterval(0);
    connect(&m_timer, &QTimer::timeout, this, &FakeHttpTransport::deliverNextStep);
}

FakeHttpTransport::~FakeHttpTransport()
{
    // 析构前停表，避免定时器回调打到半析构对象
    m_timer.stop();
    m_pending.clear();
    m_deliveries.clear();
}

void FakeHttpTransport::enqueueResponse(const FakeResponse &response)
{
    m_responses.append(response);
}

void FakeHttpTransport::setSilent(bool silent)
{
    m_silent = silent;
}

bool FakeHttpTransport::isSilent() const
{
    return m_silent;
}

quint64 FakeHttpTransport::post(const HttpRequestSpec &spec, IHttpSink *pSink)
{
    // 记录请求快照，供断言 URL / 头 / 体
    m_requests.append(spec);

    const quint64 id = m_nextId;
    ++m_nextId;

    // 静默模式：只记录，不回调（测空闲超时/取消兜底）
    if (m_silent)
    {
        return id;
    }

    // 无脚本：同样只记录（测试若忘记 enqueue 会表现为"永不终态"，由用例超时暴露）
    if (m_responses.isEmpty())
    {
        return id;
    }

    Delivery delivery;
    delivery.response = m_responses.takeFirst();
    delivery.pSink = pSink;
    m_deliveries.insert(id, delivery);
    m_pending.enqueue(id);
    scheduleNext();

    return id;
}

void FakeHttpTransport::abort(quint64 id)
{
    m_aborted.append(id);

    QHash<quint64, Delivery>::iterator it = m_deliveries.find(id);
    if (it != m_deliveries.end())
    {
        // 停止后续投递；置空 sink，保证取消后不再触碰被测对象
        it.value().finished = true;
        it.value().pSink = nullptr;
        m_pending.removeAll(id);
    }

    scheduleNext();
}

QList<HttpRequestSpec> FakeHttpTransport::requests() const
{
    return m_requests;
}

int FakeHttpTransport::requestCount() const
{
    return m_requests.size();
}

bool FakeHttpTransport::hasRequest() const
{
    return !m_requests.isEmpty();
}

HttpRequestSpec FakeHttpTransport::lastRequest() const
{
    if (m_requests.isEmpty())
    {
        return HttpRequestSpec();
    }

    return m_requests.last();
}

QList<quint64> FakeHttpTransport::abortedIds() const
{
    return m_aborted;
}

bool FakeHttpTransport::isDeliveryFinished(quint64 id) const
{
    QHash<quint64, Delivery>::const_iterator it = m_deliveries.constFind(id);
    if (it == m_deliveries.constEnd())
    {
        return false;
    }

    return it.value().finished;
}

bool FakeHttpTransport::allDeliveriesFinished() const
{
    QHash<quint64, Delivery>::const_iterator it = m_deliveries.constBegin();
    for (; it != m_deliveries.constEnd(); ++it)
    {
        // 任意一个未结束即返回 false（不静默失败，交给调用方决定是否等待）
        if (false == it.value().finished)
        {
            return false;
        }
    }

    return true;
}

void FakeHttpTransport::clear()
{
    m_responses.clear();
    m_requests.clear();
    m_aborted.clear();
    m_deliveries.clear();
    m_pending.clear();
    m_timer.stop();
}

void FakeHttpTransport::scheduleNext()
{
    if (m_pending.isEmpty())
    {
        return;
    }

    if (m_timer.isActive())
    {
        return;
    }

    // 间隔 0：只让出一轮事件循环，不引入真实等待
    m_timer.start(0);
}

void FakeHttpTransport::deliverNextStep()
{
    if (m_pending.isEmpty())
    {
        return;
    }

    const quint64 id = m_pending.head();
    QHash<quint64, Delivery>::iterator it = m_deliveries.find(id);
    if (it == m_deliveries.end())
    {
        // 已清理：出队后继续
        m_pending.dequeue();
        scheduleNext();
        return;
    }

    if (it.value().finished)
    {
        m_pending.dequeue();
        scheduleNext();
        return;
    }

    IHttpSink *pSink = it.value().pSink;
    if (nullptr == pSink)
    {
        m_pending.dequeue();
        scheduleNext();
        return;
    }

    // 第 1 步：响应头（每个请求只发一次）
    if (false == it.value().headersSent)
    {
        it.value().headersSent = true;
        const int status = it.value().response.status;
        const QMap<QString, QString> headers = it.value().response.headers;
        pSink->onHeaders(status, headers);
        scheduleNext();
        return;
    }

    // 第 2 步：逐块投递数据（一次一块，保证顺序）
    if (it.value().chunkIndex < it.value().response.chunks.size())
    {
        const int index = it.value().chunkIndex;
        const QByteArray chunk = it.value().response.chunks.at(index);
        it.value().chunkIndex = index + 1;
        pSink->onData(chunk);
        scheduleNext();
        return;
    }

    // 第 3 步：结束或网络错误
    if (it.value().response.finishAfterChunks)
    {
        const int networkError = it.value().response.networkError;
        it.value().finished = true;
        m_pending.dequeue();
        pSink->onFinished(networkError);
        scheduleNext();
        return;
    }

    // finishAfterChunks == false：投递完数据后保持静默（模拟服务端不再说话）
}

} // namespace testing
} // namespace axon
