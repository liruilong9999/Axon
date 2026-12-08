/**
 * @file   OpenAiCompatibleProvider.cpp
 * @brief  `createOpenAiCompatibleProvider()` 实现：请求组装、SSE 解析、事件投递、取消与超时。
 *
 * 设计依据：02 分册 §2.1（事件契约）、§2.3（线程与生命周期）、§3（协议）、§5（SSE）、
 * §6.2（tool_calls 聚合）、§7（错误与超时）、§8.3（P 矩阵）；裁决 R-2 / R-4 / R-5 / R-7 / R-9。
 *
 * 实现结构：
 * - `RequestState`：一次请求的全部状态（字节缓冲、分帧器、聚合器、定时器、sink 弱引用），
 *   同时实现内部端口 `IHttpSink`，由传输逐个请求回调（一个 provider 可承载多个在途请求）。
 * - `ProviderImpl`：端口 `LlmProvider` 的实现（非线程安全、绑定创建线程），
 *   负责本地校验、事件队列投递与"终态唯一"的单一收口。
 *
 * 关键契约（与 `lib/Tests/tst_sse.cpp` 一一对应）：
 * 1. `sendChat` 只做校验与登记，**绝不同步回调**：所有事件经
 *    `QMetaObject::invokeMethod(sink, ..., Qt::QueuedConnection)` 投递（P-18），
 *    并且以 sink 作 context object —— sink 先析构时未投递事件被 Qt 丢弃（P-18）。
 * 2. 本地校验（baseUrl / 密钥 / 线程）在 `transport->post()` **之前**完成，失败返回 0、
 *    不发请求、不回调（P-02 / P-03 / P-16）。
 * 3. 终态唯一：`onFinished` XOR `onError` XOR `onCancelled`，由 `markTerminal()` 单一收口。
 * 4. 一行坏帧只记 warning 跳过，连续 3 帧才 `ParseError` + abort（P-07 / 02 §7.2）。
 * 5. 单层 1 MiB（未分帧缓冲与单事件）超限 → `ParseError` + abort（P-19 / R-4）。
 * 6. 非流式与"流式请求收到 application/json"共用同一 JSON→事件路径：不发 `onStreamStarted`，
 *    恰好一次 `onContentDelta(全文)` + `onFinished`（P-01 / P-12 / P-15 / R-2）。
 * 7. 超时归属（02 §7.3、t54 裁决）：适配器只计三档中的两档——
 *    `connectTimeoutMs`（`sendChat` 起至收到响应头，命中 `Timeout(detail=connect)` + abort）
 *    与 `streamIdleTimeoutMs`（流空闲，命中 `Timeout(detail=idle)` + abort）；
 *    `requestTimeoutMs` 是**核心域**的整轮超时，适配器**不消费**（它覆盖含工具循环的多轮请求，
 *    在适配器按单次请求计时会误砍整轮）。
 *
 * 线程：全部代码只在 provider 所属线程执行（传输与定时器都在该线程）。
 * 异常：所有入口 `try/catch (...)` 收口为 `Error`，绝不向库外抛异常（01 分册 E1～E6）。
 *
 * 未编译验证（仓库无 C++/Qt 套件）。
 */
#include "OpenAiCompatibleProvider.h"

#include <QtCore/QByteArray>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QMetaObject>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QString>
#include <QtCore/QTimer>
#include <QtCore/QUrl>

#include <Axon/Version.h>

#include "internal/AxonLog.h"
#include "internal/ThreadCheck.h"

// 内部传输端口：协议层只依赖端口形状，不碰传输实现（分层守卫要求 include 路径里不出现传输适配器目录）
#include "../net/IHttpTransport.h"
#include "ErrorMapper.h"
#include "JsonCodec.h"
#include "SseParser.h"

namespace axon {
namespace internal {

namespace {

/// JSON 响应体（非流式/降级）缓冲上限（字节）；超限按 ParseError 处理，防网关刷内存
constexpr int kMaxJsonBodyBytes = 8 * 1024 * 1024;

/// 错误体保留上限（字节，02 §7.2 规则 2）
constexpr int kMaxErrorBodyBytes = 64 * 1024;

/// 连续坏帧上限：连续 3 帧解析失败才判 `ParseError`（02 §7.2 规则 4、P-07）
constexpr int kMaxConsecutiveBadFrames = 3;

/// 空闲超时下限（毫秒）：`ProviderConfig::streamIdleTimeoutMs` 的合法范围下限（02 §7.3）
constexpr int kMinIdleTimeoutMs = 1000;

/**
 * @brief baseUrl 规范化（02 §3.4）：去空白、去末尾所有 `/`、必要时补 `/chat/completions`。
 * @param configured 配置里的 baseUrl（QString，非 QUrl）
 * @param pEndpoint  输出：实际请求 URL 文本
 * @return true 合法；false 非法（非 http(s)、缺 host、或远程明文 http）
 * @note **不自动补 `/v1`**：猜错比报错更贵，选择权留给配置（02 §3.4 规则 4）。
 */
bool normalizeEndpointUrl(const QString &configured, QString *pEndpoint)
{
    const QString trimmed = configured.trimmed();
    if (true == trimmed.isEmpty())
    {
        return false;
    }

    QString candidate = trimmed;
    while (true == candidate.endsWith('/'))
    {
        candidate.chop(1);
    }
    if (false == candidate.endsWith(QString("/chat/completions")))
    {
        candidate += QString("/chat/completions");
    }

    const QUrl url(candidate, QUrl::StrictMode);
    if (false == url.isValid() || true == url.host().isEmpty())
    {
        return false;
    }

    const QString scheme = url.scheme().toLower();
    if (QString("https") == scheme)
    {
        // 推荐路径：全程 TLS
    }
    else if (QString("http") == scheme)
    {
        // 明文 http 只允许本机（防密钥明文外发，02 §3.4 规则 1）
        const QString host = url.host().toLower();
        if (QString("localhost") != host && QString("127.0.0.1") != host && QString("::1") != host)
        {
            return false;
        }
    }
    else
    {
        return false;
    }

    *pEndpoint = url.toString();
    return true;
}

/**
 * @brief 大小写不敏感地删除同名头（`extraHeaders` 覆盖默认头时用）。
 * @param pHeaders 目标头表
 * @param name     头名
 */
void removeHeaderCaseInsensitive(QMap<QString, QString> *pHeaders, const QString &name)
{
    const QList<QString> keys = pHeaders->keys();
    for (int index = 0; index < keys.size(); ++index)
    {
        if (0 == keys.at(index).compare(name, Qt::CaseInsensitive))
        {
            pHeaders->remove(keys.at(index));
        }
    }
}

/**
 * @brief 组装请求头（02 §3.1）：默认头 + Bearer + `extraHeaders` 覆盖。
 * @param config 配置快照
 * @param stream 是否流式（决定 `Accept`）
 * @return 请求头（`Authorization` 可能缺席：密钥与 `extraHeaders` 都没给时）
 */
QMap<QString, QString> buildHeaders(const ProviderConfig &config, bool stream)
{
    QMap<QString, QString> headers;
    headers.insert(QString("Content-Type"), QString("application/json"));
    headers.insert(QString("Accept"),
                   stream ? QString("text/event-stream") : QString("application/json"));
    headers.insert(QString("User-Agent"), QString("Axon/") + version());

    // 密钥唯一载体是 ProviderConfig（R-3）；空密钥时由调用方在 post 之前拒绝
    const QString apiKey = config.apiKey();
    if (false == apiKey.isEmpty())
    {
        headers.insert(QString("Authorization"), QString("Bearer ") + apiKey);
    }

    // extraHeaders 覆盖同名头（大小写不敏感）：自建网关常用自定义鉴权头，以配置为准（P-03）
    QHash<QString, QString>::const_iterator it = config.extraHeaders.constBegin();
    for (; it != config.extraHeaders.constEnd(); ++it)
    {
        removeHeaderCaseInsensitive(&headers, it.key());
        headers.insert(it.key(), it.value());
    }
    return headers;
}

/// 构造 `ParseError`（解析失败：不重试，网关版本/地址不符）
Error makeParseError(const QString &message)
{
    Error error;
    error.code = ErrorCode::ParseError;
    error.message = message;
    error.retryable = false;
    return error;
}

/// 构造 `InternalError`（兜底异常，属库缺陷）
Error makeInternalError(const QString &message)
{
    Error error;
    error.code = ErrorCode::InternalError;
    error.message = message;
    error.retryable = false;
    return error;
}

/// 判定 `finish_reason` 是否属于"异常结束"（02 §7.1：AbnormalFinish）
bool isAbnormalFinish(FinishReason reason)
{
    if (FinishReason::ContentFilter == reason)
    {
        return true;
    }
    if (FinishReason::InsufficientResource == reason)
    {
        return true;
    }
    if (FinishReason::Aborted == reason)
    {
        return true;
    }
    return false;
}

/// 构造 `AbnormalFinish` 错误（Error 不带正文，R-5；已生成内容仍在 delta 里）
Error makeAbnormalFinishError(FinishReason reason)
{
    Error error;
    error.code = ErrorCode::AbnormalFinish;
    error.message = QString("服务端异常结束本轮（finish_reason=")
                    + finishReasonToWire(reason)
                    + QString("），已生成的内容请以 delta 为准");
    error.retryable = false;
    return error;
}

} // namespace

/// 前置声明：请求状态与实现（定义顺序见下）
struct RequestState;
class ProviderImpl;

/**
 * @brief 在途请求状态（同时是传输端口的回调目标）。
 *
 * 生命周期：`sendChat` 创建 → `markTerminal` 移出在途表并 `deleteLater()`；
 * provider 析构时对仍在途的实例直接 `delete`。定时器是它的子对象，随它销毁。
 *
 * 所有字段只在 provider 所属线程读写（无锁、无原子）。
 */
struct RequestState : public QObject, public IHttpSink
{
    /// 构造：无父对象（生命周期由 provider 的在途表管理）
    RequestState();

    /// 传输回调：响应头（转发给 provider）
    void onHeaders(int status, const QMap<QString, QString> &headers) override;

    /// 传输回调：响应体字节（转发给 provider）
    void onData(const QByteArray &chunk) override;

    /// 传输回调：传输结束（`networkError == 0` 表示正常）
    void onFinished(int networkError) override;

    ProviderImpl *pProvider = nullptr;      ///< 所属 provider（非拥有，生命周期长于本对象）
    quint64 id = 0;                         ///< provider 侧请求标识（`sendChat` 返回值）
    quint64 transportId = 0;                ///< 传输侧请求标识（用于 `abort`；0 = 未发出）
    QPointer<ILlmSink> pSink;               ///< 事件接收方弱引用：sink 先析构时自动置空（P-18）

    bool streamRequested = true;            ///< 调用方是否要流式（`ChatRequest::stream`）
    bool terminal = false;                  ///< 终态是否已投递（终态唯一，重复入口一律忽略）
    bool transportFinished = false;         ///< 传输是否已回调 `onFinished`
    bool transportAborted = false;          ///< 是否已 `abort` 传输（避免重复 abort）
    bool headersReceived = false;           ///< 是否已收到响应头
    int status = 0;                         ///< HTTP 状态码（0 = 未拿到）
    bool jsonMode = false;                  ///< 响应按完整 JSON 解析（非流式或流式降级）
    bool bodyTooLarge = false;              ///< 响应体是否已超上限（截断后不再追加）
    QByteArray body;                        ///< 完整 JSON / 错误体缓冲
    QMap<QString, QString> responseHeaders; ///< 响应头快照（`Retry-After` / `Content-Type`）
    SseParser parser;                       ///< SSE 分帧器（每请求独立缓冲）
    int badFrames = 0;                      ///< 连续坏帧计数（好帧即清零）
    bool startedSent = false;               ///< 是否已发 `onStreamStarted`（至多一次）
    bool doneSeen = false;                  ///< 是否收到 `data: [DONE]`
    bool finishSeen = false;                ///< 是否收到非空 `finish_reason`
    FinishReason finishReason = FinishReason::Unknown;  ///< 结束原因（最近一次非空值）
    TokenUsage usage;                       ///< 用量（只认最后一次非空 `usage`）
    QMap<int, ToolCall> toolCalls;          ///< 工具调用聚合表（按 `index` 升序，P-08/P-09）
    QTimer *pIdleTimer = nullptr;           ///< 流式空闲超时定时器（子对象）
    QTimer *pHeaderTimer = nullptr;         ///< 响应头超时定时器（connectTimeoutMs；权威计时，子对象）
    QElapsedTimer lastActivity;             ///< 上次收到字节的时刻（`StreamInterrupted` 的 detail）
};

/**
 * @brief 协议适配器实现（`LlmProvider` 的内部落地）。
 *
 * 不导出、不带 `Q_OBJECT`：只用 `QObject` 作定时器连接的上下文与父对象，
 * 因此无需 moc，也不会污染公开 ABI。
 */
class ProviderImpl : public QObject, public LlmProvider
{
public:
    /**
     * @brief 构造适配器（工厂调用；不做配置校验）。
     * @param config     后端配置快照
     * @param pTransport 传输端口（非拥有；可为 `nullptr`，此时所有请求都被拒绝）
     */
    ProviderImpl(const ProviderConfig &config, IHttpTransport *pTransport);

    /// 析构：中止所有在途请求，且不再投递任何事件。
    ~ProviderImpl() override;

    /// 发起请求（实现 `LlmProvider`）：只做校验与登记，立即返回。
    quint64 sendChat(const ChatRequest &request, ILlmSink *pSink) override;

    /// 取消请求（实现 `LlmProvider`）：幂等；终态经 `onCancelled` 异步送达。
    void cancel(quint64 requestId) override;

    // ---- 传输回调（由 RequestState 转发；只在 provider 线程执行） ----

    /// 处理响应头（决定流式/JSON 降级，启动空闲计时）
    void handleHeaders(RequestState *pState, int status, const QMap<QString, QString> &headers);

    /// 处理响应体字节（流式分帧 / JSON 缓冲）
    void handleData(RequestState *pState, const QByteArray &chunk);

    /// 处理传输结束（正常收尾、错误映射或流中断）
    void handleFinished(RequestState *pState, int networkError);

private:
    // ---- 事件投递（一律队列投递；sink 为空时静默丢弃，绝不回调野指针） ----
    void ensureStarted(RequestState *pState);
    void emitReasoning(RequestState *pState, const QString &text);
    void emitContent(RequestState *pState, const QString &text);
    void queueToolCalls(RequestState *pState, const QList<ToolCall> &calls);
    void queueFinished(RequestState *pState, FinishReason reason, const TokenUsage &usage);
    void queueError(RequestState *pState, const Error &error);
    void queueCancelled(RequestState *pState);

    // ---- 终态收口（finished XOR failed XOR cancelled） ----
    void markTerminal(RequestState *pState);
    void completeSuccess(RequestState *pState, FinishReason reason, const TokenUsage &usage);
    void failRequest(RequestState *pState, const Error &error);
    void finishCancelled(RequestState *pState);

    // ---- 解析推进 ----
    void applyChunk(RequestState *pState, const StreamChunk &chunk);
    void finishStream(RequestState *pState);
    void completeFromJson(RequestState *pState);
    QList<ToolCall> collectToolCalls(const RequestState &state) const;

    // ---- 超时 ----
    void startIdleTimer(RequestState *pState);
    void onIdleTimeout(quint64 requestId);
    void onHeaderTimeout(quint64 requestId);

    ProviderConfig m_config;                 ///< 配置快照（值语义，装配期只读）
    IHttpTransport *m_pTransport;            ///< 传输端口（非拥有）
    ThreadCheck m_threadCheck;               ///< 线程亲和检查（创建线程即归属线程）
    AxonLog m_log;                           ///< 库内日志器（默认 Info 阈值）
    QHash<quint64, RequestState *> m_states; ///< 在途请求（key = 请求标识）
    quint64 m_nextId;                        ///< 下一个请求标识
};

// ---------------------------------------------------------------------------
// RequestState：传输端口回调的门面（把调用转给 provider）
// ---------------------------------------------------------------------------

RequestState::RequestState()
    : QObject(nullptr)
{
}

void RequestState::onHeaders(int status, const QMap<QString, QString> &headers)
{
    if (nullptr != pProvider)
    {
        pProvider->handleHeaders(this, status, headers);
    }
}

void RequestState::onData(const QByteArray &chunk)
{
    if (nullptr != pProvider)
    {
        pProvider->handleData(this, chunk);
    }
}

void RequestState::onFinished(int networkError)
{
    if (nullptr != pProvider)
    {
        pProvider->handleFinished(this, networkError);
    }
}

// ---------------------------------------------------------------------------
// ProviderImpl：构造与析构
// ---------------------------------------------------------------------------

ProviderImpl::ProviderImpl(const ProviderConfig &config, IHttpTransport *pTransport)
    : m_config(config)
    , m_pTransport(pTransport)
    , m_threadCheck()
    , m_log()
    , m_nextId(1)
{
}

ProviderImpl::~ProviderImpl()
{
    // 析构时不再投递事件：逐个中止在途请求并释放状态（02 §2.3 销毁顺序）
    const QList<quint64> ids = m_states.keys();
    for (int index = 0; index < ids.size(); ++index)
    {
        RequestState *pState = m_states.value(ids.at(index), nullptr);
        if (nullptr == pState)
        {
            continue;
        }

        pState->terminal = true;
        pState->pSink.clear();  // 之后即使有迟到回调也不会碰 sink
        if (nullptr != pState->pIdleTimer)
        {
            pState->pIdleTimer->stop();
            pState->pIdleTimer = nullptr;
        }
        if (nullptr != pState->pHeaderTimer)
        {
            pState->pHeaderTimer->stop();
            pState->pHeaderTimer = nullptr;
        }
        if (false == pState->transportFinished && 0 != pState->transportId
            && nullptr != m_pTransport)
        {
            m_pTransport->abort(pState->transportId);
        }
        delete pState;
    }
    m_states.clear();
}

// ---------------------------------------------------------------------------
// ProviderImpl：sendChat / cancel
// ---------------------------------------------------------------------------

quint64 ProviderImpl::sendChat(const ChatRequest &request, ILlmSink *pSink)
{
    if (nullptr == pSink)
    {
        m_log.warning(QString("axon.provider"), QString("请求未提供事件接收方，已拒绝受理"));
        return 0;
    }

    // 线程亲和：Debug 断言；Release 返回 false（R-7）。判定在 post 之前（P-16）
    if (false == m_threadCheck.checkCurrentThread("OpenAiCompatibleProvider::sendChat"))
    {
        m_log.warning(QString("axon.provider"),
                      QString("跨线程调用 sendChat：provider 只能在创建它的线程使用，已拒绝受理"));
        return 0;
    }

    if (nullptr == m_pTransport)
    {
        m_log.critical(QString("axon.provider"),
                       QString("未注入 HTTP 传输，无法发起请求（组合根装配错误）"));
        return 0;
    }

    RequestState *pState = nullptr;
    try
    {
        // 1) baseUrl 规范化与校验（02 §3.4）：非法即拒绝受理，不发请求（P-02）
        QString endpoint;
        if (false == normalizeEndpointUrl(m_config.baseUrl, &endpoint))
        {
            m_log.warning(QString("axon.provider"),
                          QString("baseUrl 非法（只支持 https；http 仅限本机），已拒绝受理：")
                              + AxonLog::redactUrl(m_config.baseUrl));
            return 0;
        }

        // 2) 鉴权头：密钥为空且 extraHeaders 也没给 Authorization → 拒绝受理（P-03、R-3）
        const QMap<QString, QString> headers = buildHeaders(m_config, request.stream);
        if (true == headerValue(headers, QString("Authorization")).isEmpty())
        {
            m_log.warning(QString("axon.provider"),
                          QString("未配置 API Key，已拒绝受理（首次请求前本地拦截，未发请求）"));
            return 0;
        }

        // 3) 请求体：只消费 ChatRequest（extraBody 已由核心域合并完成，P-20）
        HttpRequestSpec spec;
        spec.url = QUrl(endpoint);
        spec.headers = headers;
        spec.body = buildRequestBody(request, m_config);

        // 4) 登记在途请求；"sendChat 起至收到响应头"由 connectTimeoutMs 计时（02 §7.3）
        //    注意：requestTimeoutMs 是**核心域**的整轮超时（覆盖含工具循环的多轮请求），
        //    适配器不得消费它——在单次请求上用它计时会误砍整轮（t54 裁决）。
        pState = new RequestState();
        pState->pProvider = this;
        pState->pSink = pSink;
        pState->id = m_nextId;
        ++m_nextId;
        pState->streamRequested = request.stream;
        pState->lastActivity.start();
        m_states.insert(pState->id, pState);

        if (0 < m_config.connectTimeoutMs)
        {
            pState->pHeaderTimer = new QTimer(pState);
            pState->pHeaderTimer->setSingleShot(true);
            const quint64 requestId = pState->id;
            connect(pState->pHeaderTimer, &QTimer::timeout, this, [this, requestId]() {
                this->onHeaderTimeout(requestId);
            });
            pState->pHeaderTimer->start(m_config.connectTimeoutMs);
        }

        // 5) 唯一真正的 IO 入口：传输异步投递结果（回调一律走队列投递）
        const quint64 transportId = m_pTransport->post(spec, pState);
        if (0 == transportId)
        {
            m_log.warning(QString("axon.provider"), QString("传输拒绝受理请求，已按失败收口"));
            RequestState *pFailed = pState;
            pState = nullptr;
            markTerminal(pFailed);
            return 0;
        }
        pState->transportId = transportId;
        return pState->id;
    }
    catch (...)
    {
        m_log.critical(QString("axon.provider"),
                       QString("组装请求时发生未预期异常，已拒绝受理"));
        if (nullptr != pState && false == pState->terminal)
        {
            pState->pSink.clear();
            markTerminal(pState);
        }
        return 0;
    }
}

void ProviderImpl::cancel(quint64 requestId)
{
    if (false == m_threadCheck.checkCurrentThread("OpenAiCompatibleProvider::cancel"))
    {
        m_log.warning(QString("axon.provider"),
                      QString("跨线程调用 cancel：provider 只能在创建它的线程使用，已忽略"));
        return;
    }

    try
    {
        RequestState *pState = m_states.value(requestId, nullptr);
        // 未知或已结束的 id：幂等空操作（不记错误、不回调，P-13）
        if (nullptr == pState || true == pState->terminal)
        {
            return;
        }
        finishCancelled(pState);
    }
    catch (...)
    {
        m_log.critical(QString("axon.provider"), QString("取消请求时发生未预期异常，已忽略"));
    }
}

// ---------------------------------------------------------------------------
// ProviderImpl：传输回调
// ---------------------------------------------------------------------------

void ProviderImpl::handleHeaders(RequestState *pState, int status,
                                 const QMap<QString, QString> &headers)
{
    if (true == pState->terminal || true == pState->headersReceived)
    {
        return;
    }

    try
    {
        pState->headersReceived = true;
        pState->status = status;
        pState->responseHeaders = headers;
        pState->lastActivity.start();

        // 响应头已到：响应头超时到此为止
        if (nullptr != pState->pHeaderTimer)
        {
            pState->pHeaderTimer->stop();
            pState->pHeaderTimer->deleteLater();
            pState->pHeaderTimer = nullptr;
        }

        // 非 2xx：不解析 SSE，只收集错误体（上限 64 KiB），等传输结束后按 02 §7.2 映射
        if (200 > status || 300 <= status)
        {
            return;
        }

        const QString contentType = headerValue(headers, QString("Content-Type"));
        // 流式请求收到 application/json：网关不支持流式 → 走与非流式相同的降级路径（P-12）
        pState->jsonMode =
            (true == contentType.contains(QString("application/json"), Qt::CaseInsensitive))
            || (false == pState->streamRequested);
        if (false == pState->jsonMode)
        {
            startIdleTimer(pState);
        }
    }
    catch (...)
    {
        failRequest(pState, makeInternalError(QString("处理响应头时发生未预期异常")));
    }
}

void ProviderImpl::handleData(RequestState *pState, const QByteArray &chunk)
{
    if (true == pState->terminal || true == chunk.isEmpty())
    {
        return;
    }

    try
    {
        pState->lastActivity.start();

        // 头未到就收到数据：传输契约被破坏，忽略（不静默失败：由传输自身报错）
        if (false == pState->headersReceived)
        {
            return;
        }

        // 非 2xx：只缓冲错误体
        if (200 > pState->status || 300 <= pState->status)
        {
            if (false == pState->bodyTooLarge)
            {
                pState->body.append(chunk);
                if (pState->body.size() > kMaxErrorBodyBytes)
                {
                    pState->body.truncate(kMaxErrorBodyBytes);
                    pState->bodyTooLarge = true;
                }
            }
            return;
        }

        // 完整 JSON（非流式或降级）：只缓冲，等传输结束再一次性解析
        if (true == pState->jsonMode)
        {
            if (false == pState->bodyTooLarge)
            {
                pState->body.append(chunk);
                if (pState->body.size() > kMaxJsonBodyBytes)
                {
                    pState->body.clear();
                    pState->bodyTooLarge = true;
                    failRequest(pState, makeParseError(
                        QString("响应体超过上限（8 MiB），无法按完整 JSON 解析")));
                }
            }
            return;
        }

        // 流式：任意字节（含 `: keep-alive` 注释）都重置空闲超时（02 §7.3）
        startIdleTimer(pState);

        QList<SseFrame> frames;
        if (false == pState->parser.feed(chunk, &frames))
        {
            failRequest(pState, makeParseError(
                QString("响应流超过 1 MiB 单层上限（未分帧缓冲或单个事件），已中断解析")));
            return;
        }

        for (int index = 0; index < frames.size(); ++index)
        {
            if (true == pState->terminal)
            {
                return;
            }

            const SseFrame &frame = frames.at(index);
            if (SseFrame::Kind::Done == frame.kind)
            {
                pState->doneSeen = true;
                finishStream(pState);
                return;
            }

            const StreamChunk parsed = parseStreamChunk(frame.data);
            if (false == parsed.valid)
            {
                // 单帧坏不杀流：记 warning 跳过；连续 3 帧才判协议不兼容（P-07）
                ++pState->badFrames;
                m_log.warning(QString("axon.provider"),
                              QString("跳过一帧无法解析的 SSE 数据（连续第 ")
                                  + QString::number(pState->badFrames) + QString(" 帧）"));
                if (pState->badFrames >= kMaxConsecutiveBadFrames)
                {
                    failRequest(pState, makeParseError(
                        QString("连续多帧 SSE 数据无法解析，判定协议不兼容，已中断解析")));
                    return;
                }
                continue;
            }

            pState->badFrames = 0;
            applyChunk(pState, parsed);
        }
    }
    catch (...)
    {
        failRequest(pState, makeInternalError(QString("处理响应字节时发生未预期异常")));
    }
}

void ProviderImpl::handleFinished(RequestState *pState, int networkError)
{
    if (true == pState->terminal)
    {
        return;
    }

    try
    {
        pState->transportFinished = true;
        if (nullptr != pState->pIdleTimer)
        {
            pState->pIdleTimer->stop();
        }
        if (nullptr != pState->pHeaderTimer)
        {
            pState->pHeaderTimer->stop();
        }

        // 1) 传输层错误优先（02 §7.2 规则 1）：此时 HTTP 状态可能为 0
        if (0 != networkError)
        {
            failRequest(pState, mapNetworkError(networkError));
            return;
        }

        // 2) 没有任何响应头：连接被静默掐断
        if (false == pState->headersReceived)
        {
            Error error;
            error.code = ErrorCode::NetworkError;
            error.message = QString("网络错误：未收到服务端响应头，请检查网络与 baseUrl");
            error.detail = QString("missing-headers");
            error.retryable = true;
            failRequest(pState, error);
            return;
        }

        if (0 == pState->status)
        {
            Error error;
            error.code = ErrorCode::NetworkError;
            error.message = QString("网络错误：未拿到有效 HTTP 状态码，请检查网络与 baseUrl");
            error.detail = QString("missing-status");
            error.retryable = true;
            failRequest(pState, error);
            return;
        }

        // 3) 非 2xx：映射 HTTP 错误（P-10 / P-11）
        if (200 > pState->status || 300 <= pState->status)
        {
            failRequest(pState, mapHttpError(pState->status, pState->body,
                                             pState->responseHeaders));
            return;
        }

        // 4) 完整 JSON：一次性解析后合成事件（非流式 / 降级，P-01 / P-12 / P-15）
        if (true == pState->jsonMode)
        {
            completeFromJson(pState);
            return;
        }

        // 5) 流式：有 finish_reason 也算正常结束（部分网关不发 [DONE]，02 §5.4）
        if (true == pState->finishSeen)
        {
            completeSuccess(pState, pState->finishReason, pState->usage);
            return;
        }

        // 6) 既无 [DONE] 也无 finish_reason：流中断（R-5：Error 不带正文）
        Error error;
        error.code = ErrorCode::StreamInterrupted;
        error.message = QString("流式响应中断：未收到结束标记与 finish_reason，已收到的部分内容请以 delta 为准");
        error.detail = QString("距上次收到字节 ") + QString::number(pState->lastActivity.elapsed())
                       + QString(" 毫秒");
        error.retryable = true;
        failRequest(pState, error);
    }
    catch (...)
    {
        failRequest(pState, makeInternalError(QString("处理传输结束时发生未预期异常")));
    }
}

// ---------------------------------------------------------------------------
// ProviderImpl：解析推进
// ---------------------------------------------------------------------------

void ProviderImpl::applyChunk(RequestState *pState, const StreamChunk &chunk)
{
    ensureStarted(pState);

    if (true == chunk.delta.hasReasoning)
    {
        emitReasoning(pState, chunk.delta.reasoning);
    }
    if (true == chunk.delta.hasContent)
    {
        emitContent(pState, chunk.delta.content);
    }

    for (int index = 0; index < chunk.toolCalls.size(); ++index)
    {
        const ToolCallDelta &delta = chunk.toolCalls.at(index);
        // QMap 以 index 为键：天然按 index 升序（P-08 / P-09）
        ToolCall &call = pState->toolCalls[delta.index];
        if (true == call.id.isEmpty() && false == delta.id.isEmpty())
        {
            call.id = delta.id;
        }
        if (true == call.name.isEmpty() && false == delta.name.isEmpty())
        {
            call.name = delta.name;
        }
        // arguments 是**文本拼接**，不是对象合并（02 §6.2 规则 3）
        if (false == delta.arguments.isEmpty())
        {
            call.argumentsJson += delta.arguments;
        }
    }

    // 只认最后一次非空的 usage（DeepSeek 附在最后一个内容块上，02 §4.2 第 8 条）
    if (true == chunk.delta.hasUsage)
    {
        pState->usage = chunk.delta.usage;
    }
    if (true == chunk.delta.hasFinishReason)
    {
        pState->finishSeen = true;
        pState->finishReason = chunk.delta.finishReason;
    }
}

void ProviderImpl::finishStream(RequestState *pState)
{
    if (true == pState->terminal)
    {
        return;
    }
    ensureStarted(pState);
    // `[DONE]` 未伴随 finish_reason 时按正常结束处理（P-04 / P-06 变体 A）
    const FinishReason reason =
        (true == pState->finishSeen) ? pState->finishReason : FinishReason::Stop;
    completeSuccess(pState, reason, pState->usage);
}

void ProviderImpl::completeFromJson(RequestState *pState)
{
    if (true == pState->terminal)
    {
        return;
    }

    const CompletionResult result = parseCompletion(pState->body);
    if (false == result.valid)
    {
        Error error = makeParseError(
            QString("响应体不是可解析的 chat.completion 结构，无法交付结果"));
        error.detail = QString("响应体长度 ") + QString::number(pState->body.size())
                       + QString(" 字节");
        failRequest(pState, error);
        return;
    }

    // 非流式与降级同源：**不发 onStreamStarted**，只合成一次全文增量（R-2）
    if (false == result.reasoning.isEmpty())
    {
        emitReasoning(pState, result.reasoning);
    }
    if (false == result.content.isEmpty())
    {
        emitContent(pState, result.content);
    }

    pState->toolCalls.clear();
    for (int index = 0; index < result.toolCalls.size(); ++index)
    {
        pState->toolCalls.insert(index, result.toolCalls.at(index));
    }
    pState->usage = result.usage;
    completeSuccess(pState, result.finishReason, result.usage);
}

QList<ToolCall> ProviderImpl::collectToolCalls(const RequestState &state) const
{
    QList<ToolCall> calls;
    // QMap 迭代顺序即 index 升序：并行工具的顺序确定（P-09）
    QMap<int, ToolCall>::const_iterator it = state.toolCalls.constBegin();
    for (; it != state.toolCalls.constEnd(); ++it)
    {
        ToolCall call = it.value();
        // 无效聚合（既无 id 也无 name）不上报，避免把垃圾交给执行层
        if (true == call.id.isEmpty() && true == call.name.isEmpty())
        {
            continue;
        }
        // arguments 为空串时补 `{}`（无参工具，02 §6.2 规则 5）
        if (true == call.argumentsJson.isEmpty())
        {
            call.argumentsJson = QString("{}");
        }
        calls.append(call);
    }
    return calls;
}

// ---------------------------------------------------------------------------
// ProviderImpl：事件投递（一律队列投递；sink 作 context object）
// ---------------------------------------------------------------------------

void ProviderImpl::ensureStarted(RequestState *pState)
{
    if (true == pState->startedSent)
    {
        return;
    }
    pState->startedSent = true;

    ILlmSink *pSink = pState->pSink.data();
    if (nullptr == pSink)
    {
        return;
    }
    QMetaObject::invokeMethod(pSink, [pSink]() { pSink->onStreamStarted(); },
                              Qt::QueuedConnection);
}

void ProviderImpl::emitReasoning(RequestState *pState, const QString &text)
{
    if (true == text.isEmpty())
    {
        return;
    }
    ILlmSink *pSink = pState->pSink.data();
    if (nullptr == pSink)
    {
        return;
    }
    QMetaObject::invokeMethod(pSink, [pSink, text]() { pSink->onReasoningDelta(text); },
                              Qt::QueuedConnection);
}

void ProviderImpl::emitContent(RequestState *pState, const QString &text)
{
    if (true == text.isEmpty())
    {
        return;
    }
    ILlmSink *pSink = pState->pSink.data();
    if (nullptr == pSink)
    {
        return;
    }
    QMetaObject::invokeMethod(pSink, [pSink, text]() { pSink->onContentDelta(text); },
                              Qt::QueuedConnection);
}

void ProviderImpl::queueToolCalls(RequestState *pState, const QList<ToolCall> &calls)
{
    if (true == calls.isEmpty())
    {
        return;
    }
    ILlmSink *pSink = pState->pSink.data();
    if (nullptr == pSink)
    {
        return;
    }
    QMetaObject::invokeMethod(pSink, [pSink, calls]() { pSink->onToolCalls(calls); },
                              Qt::QueuedConnection);
}

void ProviderImpl::queueFinished(RequestState *pState, FinishReason reason,
                                 const TokenUsage &usage)
{
    ILlmSink *pSink = pState->pSink.data();
    if (nullptr == pSink)
    {
        return;
    }
    QMetaObject::invokeMethod(pSink,
                              [pSink, reason, usage]() { pSink->onFinished(reason, usage); },
                              Qt::QueuedConnection);
}

void ProviderImpl::queueError(RequestState *pState, const Error &error)
{
    ILlmSink *pSink = pState->pSink.data();
    if (nullptr == pSink)
    {
        return;
    }
    QMetaObject::invokeMethod(pSink, [pSink, error]() { pSink->onError(error); },
                              Qt::QueuedConnection);
}

void ProviderImpl::queueCancelled(RequestState *pState)
{
    ILlmSink *pSink = pState->pSink.data();
    if (nullptr == pSink)
    {
        return;
    }
    QMetaObject::invokeMethod(pSink, [pSink]() { pSink->onCancelled(); }, Qt::QueuedConnection);
}

// ---------------------------------------------------------------------------
// ProviderImpl：终态收口
// ---------------------------------------------------------------------------

void ProviderImpl::markTerminal(RequestState *pState)
{
    if (true == pState->terminal)
    {
        return;
    }
    pState->terminal = true;

    // 定时器是 state 的子对象：停表即可，随后连同 state 一起销毁
    if (nullptr != pState->pIdleTimer)
    {
        pState->pIdleTimer->stop();
        pState->pIdleTimer = nullptr;
    }
    if (nullptr != pState->pHeaderTimer)
    {
        pState->pHeaderTimer->stop();
        pState->pHeaderTimer = nullptr;
    }

    // 终态之后不再需要响应字节：取消/超时/[DONE] 等路径主动断连（P-13 / P-14 / P-19）
    if (false == pState->transportFinished && false == pState->transportAborted
        && 0 != pState->transportId && nullptr != m_pTransport)
    {
        pState->transportAborted = true;
        m_pTransport->abort(pState->transportId);
    }

    m_states.remove(pState->id);
    // 延迟销毁：本栈帧可能仍在传输的回调里，立即 delete 会让调用方踩到已释放对象
    pState->deleteLater();
}

void ProviderImpl::completeSuccess(RequestState *pState, FinishReason reason,
                                   const TokenUsage &usage)
{
    if (true == pState->terminal)
    {
        return;
    }

    // 异常结束（content_filter / insufficient_system_resource / aborted）：Error 不带正文（R-5）
    if (true == isAbnormalFinish(reason))
    {
        failRequest(pState, makeAbnormalFinishError(reason));
        return;
    }

    const QList<ToolCall> calls = collectToolCalls(*pState);
    markTerminal(pState);
    // onToolCalls 至多一次且早于终态（02 §2.1 第 2 条）
    if (false == calls.isEmpty())
    {
        queueToolCalls(pState, calls);
    }
    queueFinished(pState, reason, usage);
}

void ProviderImpl::failRequest(RequestState *pState, const Error &error)
{
    if (true == pState->terminal)
    {
        return;
    }

    m_log.warning(QString("axon.provider"),
                  QString("请求失败：") + error.message + QString("（status=")
                      + QString::number(pState->status) + QString("）"));
    markTerminal(pState);
    queueError(pState, error);
}

void ProviderImpl::finishCancelled(RequestState *pState)
{
    if (true == pState->terminal)
    {
        return;
    }
    // 先断连（P-13 断言 cancel 返回时 abort 已发生），再异步投递取消终态
    markTerminal(pState);
    queueCancelled(pState);
}

// ---------------------------------------------------------------------------
// ProviderImpl：超时
// ---------------------------------------------------------------------------

void ProviderImpl::startIdleTimer(RequestState *pState)
{
    int idleTimeoutMs = m_config.streamIdleTimeoutMs;
    if (idleTimeoutMs < kMinIdleTimeoutMs)
    {
        // 配置字段范围是 1000–600000；这里兜底到合法下限，避免误设 0 让流永远不断（02 §7.3）
        idleTimeoutMs = kMinIdleTimeoutMs;
    }

    if (nullptr == pState->pIdleTimer)
    {
        pState->pIdleTimer = new QTimer(pState);
        pState->pIdleTimer->setSingleShot(true);
        const quint64 requestId = pState->id;
        connect(pState->pIdleTimer, &QTimer::timeout, this, [this, requestId]() {
            this->onIdleTimeout(requestId);
        });
    }
    pState->pIdleTimer->start(idleTimeoutMs);
}

void ProviderImpl::onIdleTimeout(quint64 requestId)
{
    RequestState *pState = m_states.value(requestId, nullptr);
    if (nullptr == pState || true == pState->terminal)
    {
        return;
    }
    if (true == pState->doneSeen)
    {
        return;
    }

    Error error;
    error.code = ErrorCode::Timeout;
    error.message = QString("流式响应空闲超时：长时间未收到任何字节，已中断（已收到的部分内容请以 delta 为准）");
    error.detail = QString("idle");
    error.retryable = true;
    m_log.warning(QString("axon.provider"),
                  QString("流式响应空闲超时（超过 ")
                      + QString::number(m_config.streamIdleTimeoutMs) + QString(" 毫秒），已断连"));
    failRequest(pState, error);
}

void ProviderImpl::onHeaderTimeout(quint64 requestId)
{
    RequestState *pState = m_states.value(requestId, nullptr);
    if (nullptr == pState || true == pState->terminal)
    {
        return;
    }
    if (true == pState->headersReceived)
    {
        return;
    }

    // 到响应头的权威计时在本类（connectTimeoutMs，sendChat 内先于 post() 起表）；
    // QtNetworkTransport 里的同名定时器只是 TCP 级兜底，两者重复时以本处为准（t54 裁决）。
    Error error;
    error.code = ErrorCode::Timeout;
    error.message = QString("连接超时：未能在时限内收到响应头，已中断");
    error.detail = QString("connect");
    error.retryable = true;
    failRequest(pState, error);
}

} // namespace internal

LlmProvider *createOpenAiCompatibleProvider(const ProviderConfig &config,
                                           IHttpTransport *pTransport)
{
    // 工厂只装配、不做配置校验：非法 baseUrl / 缺密钥必须落到 sendChat 返回 0（P-02/P-03）
    return new internal::ProviderImpl(config, pTransport);
}

} // namespace axon
