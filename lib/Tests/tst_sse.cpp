/**
 * @file   tst_sse.cpp
 * @brief  SSE 流式解析契约测试：用假传输注入字节，逐条验证 02 分册 §5 的分帧规则与 §8.3 的 P 用例。
 *
 * 覆盖：02 分册 §8.3 的 P-01～P-20 逐项对应本文件用例，见文末「P 编号覆盖表」；本文件**无延后项**。
 *
 * 约束：**不联网**（字节由 fake/FakeHttpTransport.h 注入）、**禁止 sleep**（用 QTRY_* 与有界事件泵）。
 * 环境：QtTest（`QTEST_GUILESS_MAIN`，QCoreApplication 即可）。
 *
 * **阶段 4 落地签名**（本文件依赖以下内部接口；阶段 3 只落测试代码，不编译）：
 * -----------------------------------------------------------------
 * // src/adapter/net/IHttpTransport.h
 * struct HttpRequestSpec
 * {
 *     QUrl url;                        ///< 完整请求 URL
 *     QMap<QString, QString> headers;  ///< 请求头（含 Authorization）
 *     QByteArray body;                 ///< 请求体（Compact JSON）
 * };
 * class IHttpSink
 * {
 * public:
 *     virtual void onHeaders(int status, const QMap<QString, QString> &headers) = 0;
 *     virtual void onData(const QByteArray &chunk) = 0;
 *     virtual void onFinished(int networkError) = 0;   ///< 0 = 正常
 * };
 * class IHttpTransport
 * {
 * public:
 *     virtual quint64 post(const HttpRequestSpec &spec, IHttpSink *pSink) = 0;
 *     virtual void abort(quint64 id) = 0;
 * };
 *
 * // src/adapter/protocol/OpenAiCompatibleProvider.h
 * LlmProvider *createOpenAiCompatibleProvider(const ProviderConfig &config, IHttpTransport *pTransport);
 *     // 所有权归调用方；pTransport 生命周期须长于返回的 provider
 * -----------------------------------------------------------------
 *
 * 由本文件反推出的实现要求（阶段 4 必须满足）：
 * 1. 适配器必须用 `QPointer< ILlmSink >` 或 `destroyed()` 跟踪 sink：sink 提前析构后**新产生**的事件
 *    不得解引用悬空指针（P-18 的析构用例会崩在这一点上）。
 * 2. `StreamInterrupted` 的 `message` 必须提示"以 delta 为准"（02 §5.4），本文件按 `contains("delta")` 断言。
 * 3. 工厂 `createOpenAiCompatibleProvider` **只装配、不做配置校验**：非法 baseUrl / 空密钥必须落到
 *    `sendChat` 返回 0（工厂返回值没有错误通道），否则 P-02/P-03 无从断言。
 * 4. `sendChat` 拒绝受理（返回 0）时**不得回调 sink**，且必须在 `transport->post()` **之前**判定：
 *    P-02/P-03/P-16 都断言 `requestCount()==0`。
 * 5. 空闲超时从**收到响应头**之后开始计时（P-14 用"头已到、之后再无字节"的脚本），命中后必须
 *    `abort` 并投递 `Timeout`（`detail="idle"`，`retryable=true`）。
 * 6. `ChatRequest::extraBody` 必须**原样并入请求体顶层**，不得再读 `ProviderConfig::extraBody`
 *    做二次合并（P-20；合并是核心域职责，02 §3.2 规则 4）。
 *
 * **P 编号覆盖表（02 分册 §8.3；"用例"列必须是本文件里真实存在的函数）**
 *
 * | P | 用例 | 覆盖要点 |
 * | --- | --- | --- |
 * | P-01 | `p01_nonStreamRequestHasNoStreamOptionsAndNoStarted` | `model`/`messages`/`stream` 正确；未设的采样字段不出现；`stream=false` 不带 `stream_options` |
 * | P-02 | `p02_baseUrlNormalization` | 6 种合法写法 → 实际请求 URL 与 3.4 表一致；非法 scheme / 远程明文 http → 返回 0、不发请求 |
 * | P-03 | `p03_authorizationHeaderAndOverride` | 有 key → `Bearer`；`extraHeaders` 同名覆盖；无 key → 返回 0、不发请求 |
 * | P-04 | `p04_singleByteChunksKeepUtf8` | 1 字节切片 + emoji 不出现 U+FFFD，增量拼接等于原文 |
 * | P-05 | `p05_commentsAndBlankLinesProduceNoDelta` | `: keep-alive` 与空行不产生 delta |
 * | P-06 | `p06_doneAndFinishReasonTerminateOnce` | `[DONE]` 与 `finish_reason` 两种收尾都只 finished 一次 |
 * | P-07 | `p07_streamInterruptedKeepsDeltasNoBody`、`p07_badFrameToleratedUntilThreeConsecutive` | 断流 `StreamInterrupted` + 已收增量保留 + 连续 3 帧才 `ParseError` |
 * | P-08 | `p08_toolCallsInterleavedByIndex` | 交错分片按 index 聚合，只上报一次 |
 * | P-09 | `p08_toolCallsInterleavedByIndex` | 同一用例里的并行 2 个工具：顺序按 index、数量正确 |
 * | P-10 | `p10_rateLimitedCarriesRetryAfter` | 429 + `Retry-After` → `RateLimited`、`retryAfterMs=7000`、`retryable` |
 * | P-11 | `p11_authErrorBodyRedacted` | 401 → `AuthFailed`、message 取自 `error.message`、不含密钥 |
 * | P-12 | `p12_streamingRequestJsonResponseDowngrades` | 流式请求收到 `application/json`：无 started、一次全文 delta、一次 finished |
 * | P-13 | `p13_cancelAbortsAndCancelledOnce` | `cancel()` → 假传输 `abort` 被调用、`onCancelled` 恰一次、重复 cancel 幂等 |
 * | P-14 | `p14_idleTimeoutAborts` | `Timeout`（`detail=idle`）+ `abort`（空闲超时取字段合法下限 1000 ms） |
 * | P-15 | `p15_nonStreamSuccessFullUsage` | 非流式成功：一次全文 delta + 一次 finished；usage 5 个字段全对 |
 * | P-16 | `p16_crossThreadSendChatRejected` | 跨线程 `sendChat` 返回 0、不发请求、**无 sink 回调**（中文 warning 不断言文本） |
 * | P-17 | `p17_reasoningContentEchoedWithTools` | 带 tools 的历史回传 `reasoning_content`；不带 tools 不发该键 |
 * | P-18 | `p18_eventsQueuedAndOrdered`、`p18_sinkDestroyedBeforeDelivery` | 事件在 `sendChat` 返回后才到、顺序正确；sink 先析构不崩 |
 * | P-19 | `p19_bufferAndEventLimit` | 未分帧缓冲与单事件超 1 MiB 都 `ParseError` + `abort` |
 * | P-20 | `p20_extraBodyPassthrough` | 适配器原样并入顶层键：同名键只一份、非同名并存、不套娃、不二次合并 |
 * | P-21 | —（02 无此项） | 02 §8.3 与主文档 §10.3 只定义 P-01～P-20，无 P-21 契约项，故无用例 |
 *
 * 说明：
 * - P-16 在 **Debug 构建**下适配器按 02 §2.3 / `LlmProvider.h` 允许 `Q_ASSERT` 直接中止进程，
 *   同进程无法断言，故该用例只在 **Release 语义（`QT_NO_DEBUG`）** 下执行、Debug 下 `QSKIP`；
 *   这不是延后——用例存在、Release 必跑，行为契约由 02 §2.3 锁死。
 * - P-20 的"核心域合并"（预设打底 + 顶层键浅覆盖）发生在核心域组装 `ChatRequest` 时（02 §3.2 规则 4）；
 *   本文件锁的是适配器侧"原样并入、不二次合并"，核心域的合并断言归阶段 4 的请求组装测试。
 */
#include <QtCore/QByteArray>
#include <QtCore/QChar>
#include <QtCore/QCoreApplication>
#include <QtCore/QEvent>
#include <QtCore/QEventLoop>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QPointer>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtCore/QUrl>

#include <QtTest/QtTest>

#include <Axon/Error.h>
#include <Axon/LlmProvider.h>
#include <Axon/ProviderConfig.h>
#include <Axon/Types.h>

// 阶段 4 落地：被测适配器与内部工厂（02 §2.4/§十）
#include "../Axon/src/adapter/protocol/OpenAiCompatibleProvider.h"
#include "fake/FakeHttpTransport.h"

namespace {

/// 测试用接口地址（不会真正访问：传输被 FakeHttpTransport 替换）
const char kTestBaseUrl[] = "https://api.test.local";
/// 测试用模型名
const char kTestModel[] = "test-model";
/// 测试用密钥（用于断言"错误消息不得回显密钥"）
const char kTestApiKey[] = "sk-test-key-must-not-leak";
/// 单层上限（与 02 §5.2 一致：未分帧缓冲与单个事件均 ≤ 1 MiB）
const int kSseLimitBytes = 1024 * 1024;
/// 事件泵最大轮次（有界等待，不用 sleep）
const int kPumpRounds = 200;
/// 空闲超时用的合法下限（毫秒）：`ProviderConfig::streamIdleTimeoutMs` 范围为 1000–600000，
/// 02 §8.3 P-14 据此取 1000 ms（原稿 50 ms 越界，已同步修订）
const int kTestIdleTimeoutMs = 1000;

/// 构造一个 `chat.completion.chunk` 块
QJsonObject makeChunk(const QJsonObject &delta, const QString &finishReason = QString())
{
    QJsonObject choice;
    choice.insert(QString("index"), 0);
    choice.insert(QString("delta"), delta);

    // 未给结束原因时显式写 null（与真实网关一致）
    if (finishReason.isEmpty())
    {
        choice.insert(QString("finish_reason"), QJsonValue(QJsonValue::Null));
    }
    else
    {
        choice.insert(QString("finish_reason"), QJsonValue(finishReason));
    }

    QJsonArray choices;
    choices.append(choice);

    QJsonObject chunk;
    chunk.insert(QString("object"), QString("chat.completion.chunk"));
    chunk.insert(QString("choices"), choices);
    return chunk;
}

/// 只带正文增量的块
QJsonObject contentChunk(const QString &text)
{
    QJsonObject delta;
    delta.insert(QString("content"), text);
    return makeChunk(delta);
}

/// 带工具调用分片的块（按 index 交错）
QJsonObject toolCallChunk(int index, const QString &id, const QString &name, const QString &arguments)
{
    QJsonObject function;
    function.insert(QString("name"), name);
    function.insert(QString("arguments"), arguments);

    QJsonObject toolCall;
    toolCall.insert(QString("index"), index);
    if (false == id.isEmpty())
    {
        toolCall.insert(QString("id"), id);
        toolCall.insert(QString("type"), QString("function"));
    }
    toolCall.insert(QString("function"), function);

    QJsonArray toolCalls;
    toolCalls.append(toolCall);

    QJsonObject delta;
    delta.insert(QString("tool_calls"), toolCalls);
    return makeChunk(delta);
}

/// 只带 finish_reason 的收尾块
QJsonObject finishChunk(const QString &reason)
{
    QJsonObject delta;
    return makeChunk(delta, reason);
}

/// 编码为 `data: <json>\n\n`（SSE 帧）
QByteArray sseFrame(const QJsonObject &chunk)
{
    return QByteArray("data: ")
           + QJsonDocument(chunk).toJson(QJsonDocument::Compact)
           + QByteArray("\n\n");
}

/// `data: [DONE]` 哨兵
QByteArray sseDone()
{
    return QByteArray("data: [DONE]\n\n");
}

/// 坏 JSON 帧（单帧坏不杀流，连续 3 帧才 ParseError）
QByteArray sseBadFrame()
{
    return QByteArray("data: {not-json}\n\n");
}

/// 把载荷按**每字节一块**切分（必然切在 UTF-8 字符中间）
QList<QByteArray> splitEveryByte(const QByteArray &payload)
{
    QList<QByteArray> chunks;
    for (int index = 0; index < payload.size(); ++index)
    {
        chunks.append(payload.mid(index, 1));
    }
    return chunks;
}

/// 编码完整非流式响应体（`chat.completion`）
QByteArray completionBody(const QString &text, const QString &reason)
{
    QJsonObject message;
    message.insert(QString("role"), QString("assistant"));
    message.insert(QString("content"), text);

    QJsonObject choice;
    choice.insert(QString("index"), 0);
    choice.insert(QString("message"), message);
    choice.insert(QString("finish_reason"), reason);

    QJsonArray choices;
    choices.append(choice);

    QJsonObject usage;
    usage.insert(QString("prompt_tokens"), 10);
    usage.insert(QString("completion_tokens"), 5);
    usage.insert(QString("total_tokens"), 15);
    // P-15 要锁"usage 全字段"：缓存命中（DeepSeek 用 prompt_cache_hit_tokens 别名）与思维链 token
    usage.insert(QString("prompt_cache_hit_tokens"), 4);
    QJsonObject completionDetails;
    completionDetails.insert(QString("reasoning_tokens"), 2);
    usage.insert(QString("completion_tokens_details"), completionDetails);

    QJsonObject root;
    root.insert(QString("object"), QString("chat.completion"));
    root.insert(QString("choices"), choices);
    root.insert(QString("usage"), usage);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

/// 编码 OpenAI 风格错误体
QByteArray errorBody(const QString &message, const QString &type)
{
    QJsonObject error;
    error.insert(QString("message"), message);
    error.insert(QString("type"), type);

    QJsonObject root;
    root.insert(QString("error"), error);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

/// 有界事件泵：推进事件循环至多 kPumpRounds 轮，顺带清掉延迟删除（不 sleep）
void pumpEventLoop()
{
    for (int round = 0; round < kPumpRounds; ++round)
    {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    }
}

/// 装配一份"能发请求"的最小配置（地址 / 模型 / 密钥）；各用例再按需覆盖个别字段
axon::ProviderConfig makeProviderConfig()
{
    axon::ProviderConfig config;
    config.baseUrl = QString::fromUtf8(kTestBaseUrl);
    config.model = QString::fromUtf8(kTestModel);
    config.setApiKey(QString::fromUtf8(kTestApiKey));
    return config;
}

/// 解析假传输记录的**最近一次**请求体（失败返回空对象）
QJsonObject lastRequestBody(const axon::testing::FakeHttpTransport &transport)
{
    return QJsonDocument::fromJson(transport.lastRequest().body).object();
}

/**
 * @brief 记录全部端口回调的事件接收方（不使用信号，直接断言序列）。
 *
 * 线程：与测试同线程（适配器经队列投递到本对象所属线程）。
 */
class RecordingSink : public axon::ILlmSink
{
public:
    /// 构造；父对象留空（测试里通常是栈对象或显式 new）
    explicit RecordingSink(QObject *pParent = nullptr)
        : axon::ILlmSink(pParent)
    {
    }

    void onStreamStarted() override
    {
        ++m_startedCount;
        m_trace.append(QString("started"));
    }

    void onContentDelta(const QString &text) override
    {
        m_content.append(text);
        ++m_deltaCount;
        m_trace.append(QString("delta"));
    }

    void onReasoningDelta(const QString &text) override
    {
        m_reasoning.append(text);
    }

    void onToolCalls(const QList<axon::ToolCall> &calls) override
    {
        m_toolCalls = calls;
        ++m_toolCallsCount;
        m_trace.append(QString("toolCalls"));
    }

    void onFinished(axon::FinishReason reason, const axon::TokenUsage &usage) override
    {
        m_finishReason = reason;
        m_usage = usage;
        ++m_terminalCount;
        m_trace.append(QString("finished"));
    }

    void onError(const axon::Error &error) override
    {
        m_error = error;
        ++m_errorCount;
        ++m_terminalCount;
        m_trace.append(QString("error"));
    }

    void onCancelled() override
    {
        ++m_cancelledCount;
        ++m_terminalCount;
        m_trace.append(QString("cancelled"));
    }

    /// `onStreamStarted` 次数
    int startedCount() const { return m_startedCount; }
    /// 正文增量次数
    int deltaCount() const { return m_deltaCount; }
    /// `onToolCalls` 次数
    int toolCallsCount() const { return m_toolCallsCount; }
    /// 终态次数（应恒为 1）
    int terminalCount() const { return m_terminalCount; }
    /// 失败终态次数
    int errorCount() const { return m_errorCount; }
    /// 取消终态次数
    int cancelledCount() const { return m_cancelledCount; }
    /// 已拼接的正文
    QString content() const { return m_content; }
    /// 已拼接的思维链
    QString reasoning() const { return m_reasoning; }
    /// 最近一次工具调用结果
    QList<axon::ToolCall> toolCalls() const { return m_toolCalls; }
    /// 失败信息
    axon::Error error() const { return m_error; }
    /// 结束原因
    axon::FinishReason finishReason() const { return m_finishReason; }
    /// 用量
    axon::TokenUsage usage() const { return m_usage; }
    /// 事件序列（用于顺序断言）
    QStringList trace() const { return m_trace; }

private:
    int m_startedCount = 0;              ///< onStreamStarted 次数
    int m_deltaCount = 0;                ///< 正文增量次数
    int m_toolCallsCount = 0;            ///< onToolCalls 次数
    int m_terminalCount = 0;             ///< 终态次数
    int m_errorCount = 0;                ///< 失败次数
    int m_cancelledCount = 0;            ///< 取消次数
    QString m_content;                   ///< 正文累加
    QString m_reasoning;                 ///< 思维链累加
    QList<axon::ToolCall> m_toolCalls;   ///< 工具调用结果
    axon::Error m_error;                 ///< 失败信息
    axon::FinishReason m_finishReason = axon::FinishReason::Unknown; ///< 结束原因
    axon::TokenUsage m_usage;            ///< 用量
    QStringList m_trace;                 ///< 事件序列
};

/**
 * @brief 一次脚本化请求的装配：配置 + 假传输 + 被测适配器。
 *
 * 声明顺序保证析构顺序：`provider` 先于 `transport` 销毁（避免 provider 析构时触碰已亡传输）。
 */
struct Scenario
{
    /// 装配默认配置并创建被测适配器
    Scenario()
        : Scenario(makeProviderConfig())
    {
    }

    /// 用指定配置装配（P-02 baseUrl、P-03 extraHeaders、P-14 空闲超时、P-20 extraBody 等用例）
    explicit Scenario(const axon::ProviderConfig &providerConfig)
        : config(providerConfig)
    {
        provider.reset(axon::createOpenAiCompatibleProvider(config, &transport));
    }

    /// 构造一条最小请求（单条 user 消息）
    axon::ChatRequest makeRequest(bool stream) const
    {
        axon::ChatMessage message;
        message.role = axon::MessageRole::User;
        message.content = QString("你好");

        axon::ChatRequest request;
        request.model = QString::fromUtf8(kTestModel);
        request.messages.append(message);
        request.stream = stream;
        return request;
    }

    axon::ProviderConfig config;                       ///< 适配器配置
    axon::testing::FakeHttpTransport transport;        ///< 假传输（须先于 provider 声明）
    QScopedPointer<axon::LlmProvider> provider;        ///< 被测适配器
};

/**
 * @brief 在**另一个线程**里调用一次 `sendChat`（P-16 用）。
 *
 * 只做一次调用就退出：`wait()` 是确定性收尾，不是睡眠轮询。
 * 返回值用哨兵 1 初始化，便于区分"线程没跑到"与"被拒绝受理（0）"。
 */
class CrossThreadSender : public QThread
{
public:
    CrossThreadSender(axon::LlmProvider *pProvider, const axon::ChatRequest &request, axon::ILlmSink *pSink)
        : m_pProvider(pProvider)
        , m_request(request)
        , m_pSink(pSink)
    {
    }

    /// `sendChat` 的返回值（`wait()` 之后读取）
    quint64 result() const { return m_result; }

protected:
    void run() override
    {
        m_result = m_pProvider->sendChat(m_request, m_pSink);
    }

private:
    axon::LlmProvider *m_pProvider;   ///< 被测适配器（不拥有）
    axon::ChatRequest m_request;      ///< 请求副本
    axon::ILlmSink *m_pSink;          ///< 事件接收方（不拥有）
    quint64 m_result = 1;             ///< 哨兵：1 = 线程未写入结果
};

} // namespace

/**
 * @brief SSE 解析契约测试套件（阶段 3；阶段 4 实现落地后随 CTest 运行）。
 */
class TstSse : public QObject
{
    Q_OBJECT

private slots:
    /// P-04：1 字节切片 + 中文/emoji 不出现 U+FFFD，增量拼接等于原文
    void p04_singleByteChunksKeepUtf8();
    /// P-05：注释（`: keep-alive`）与空行不产生 delta
    void p05_commentsAndBlankLinesProduceNoDelta();
    /// P-06：`[DONE]` 收尾与 `finish_reason` 收尾都只 `onFinished` 一次
    void p06_doneAndFinishReasonTerminateOnce();
    /// P-07：无 `[DONE]` 无 `finish_reason` 断流 → StreamInterrupted，部分结果留在 delta 里
    void p07_streamInterruptedKeepsDeltasNoBody();
    /// P-07 延伸：单帧坏不杀流；连续 3 帧坏才 ParseError + abort
    void p07_badFrameToleratedUntilThreeConsecutive();
    /// P-19：未分帧缓冲超限与单事件超限都 ParseError + abort
    void p19_bufferAndEventLimit();
    /// P-08/P-09：tool_calls 按 index 交错分片聚合，顺序与数量正确、只上报一次
    void p08_toolCallsInterleavedByIndex();
    /// P-10：429 + `Retry-After: 7` → RateLimited、retryAfterMs=7000、retryable=true
    void p10_rateLimitedCarriesRetryAfter();
    /// P-11：401 错误体不泄露密钥，message 取自 error.message
    void p11_authErrorBodyRedacted();
    /// P-18：事件在 `sendChat` 返回后才到，且顺序为 started→delta*→finished
    void p18_eventsQueuedAndOrdered();
    /// P-18：sink 先于投递析构不崩（队列投递以 sink 为 context object）
    void p18_sinkDestroyedBeforeDelivery();
    /// P-01/P-15：stream 标志与 stream_options；非流式响应合成一次增量且不发 started
    void p01_nonStreamRequestHasNoStreamOptionsAndNoStarted();
    /// P-12：`stream=true` 但收到 `application/json` → 降级：无 started、一次全文 delta、一次 finished
    void p12_streamingRequestJsonResponseDowngrades();
    /// P-02：baseUrl 规范化（去空白/去尾斜杠/补路径/不猜 /v1）；非法则拒绝受理且不发请求
    void p02_baseUrlNormalization();
    /// P-03：鉴权头（Bearer / extraHeaders 覆盖 / 无 key 拒绝受理且不发请求）
    void p03_authorizationHeaderAndOverride();
    /// P-13：cancel() → 假传输 abort 被调用、onCancelled 恰一次、重复 cancel 幂等
    void p13_cancelAbortsAndCancelledOnce();
    /// P-14：空闲超时（1000 ms 合法下限）→ Timeout(detail=idle) + abort
    void p14_idleTimeoutAborts();
    /// P-15：非流式成功 → 一次全文 delta + 一次 finished，usage 全字段
    void p15_nonStreamSuccessFullUsage();
    /// P-16：跨线程 `sendChat` 返回 0、不发请求、无 sink 回调（Release 语义）
    void p16_crossThreadSendChatRejected();
    /// P-17：带 tools 的历史回传 reasoning_content；不带 tools 时不发该键
    void p17_reasoningContentEchoedWithTools();
    /// P-20：extraBody 原样并入顶层键（同名只一份、非同名并存、不套娃、不二次合并）
    void p20_extraBodyPassthrough();

private:
    /// P-06 的两种收尾变体共用：喂入 chunks，断言只 finished 一次且原因一致
    void runTerminationScenario(const QList<QByteArray> &chunks, axon::FinishReason expected);
    /// 注入脚本并等待终态（返回时断言恰好一个终态）
    void runChunks(Scenario &scenario, RecordingSink &sink, const QList<QByteArray> &chunks, bool stream);
};

void TstSse::runChunks(Scenario &scenario, RecordingSink &sink, const QList<QByteArray> &chunks, bool stream)
{
    axon::testing::FakeResponse response;
    response.headers.insert(QString("Content-Type"), QString("text/event-stream"));
    response.chunks = chunks;
    scenario.transport.enqueueResponse(response);

    scenario.provider->sendChat(scenario.makeRequest(stream), &sink);

    // 异步交付：不使用 sleep，靠 QTRY 推进事件循环
    QTRY_COMPARE(sink.terminalCount(), 1);
}

void TstSse::runTerminationScenario(const QList<QByteArray> &chunks, axon::FinishReason expected)
{
    Scenario scenario;
    RecordingSink sink;
    runChunks(scenario, sink, chunks, true);

    QCOMPARE(sink.terminalCount(), 1);
    QCOMPARE(sink.errorCount(), 0);
    QCOMPARE(sink.finishReason(), expected);
    QCOMPARE(sink.startedCount(), 1);
}

void TstSse::p04_singleByteChunksKeepUtf8()
{
    const QString expected = QString::fromUtf8("你好，Axon 🌍");

    QByteArray payload;
    payload += sseFrame(contentChunk(expected));
    payload += sseDone();

    Scenario scenario;
    RecordingSink sink;
    runChunks(scenario, sink, splitEveryByte(payload), true);

    // 逐字节切分必然落在 UTF-8 字符中间；解析层必须只在完整行上解码
    QCOMPARE(sink.content(), expected);
    QVERIFY(false == sink.content().contains(QChar(0xFFFD)));
    QCOMPARE(sink.finishReason(), axon::FinishReason::Stop);
}

void TstSse::p05_commentsAndBlankLinesProduceNoDelta()
{
    QByteArray payload;
    payload += QByteArray(": keep-alive\n\n");
    payload += QByteArray("\n\n");
    payload += sseFrame(contentChunk(QString("A")));
    payload += QByteArray(": keep-alive\n\n");
    payload += sseFrame(contentChunk(QString("B")));
    payload += sseDone();

    Scenario scenario;
    RecordingSink sink;
    runChunks(scenario, sink, QList<QByteArray>() << payload, true);

    // 注释与空行不得产生空 delta；只有两段真实正文
    QCOMPARE(sink.deltaCount(), 2);
    QCOMPARE(sink.content(), QString("AB"));
    QCOMPARE(sink.terminalCount(), 1);
}

void TstSse::p06_doneAndFinishReasonTerminateOnce()
{
    // 变体 A：finish_reason 之后还有 [DONE]
    QByteArray withDone;
    withDone += sseFrame(contentChunk(QString("ok")));
    withDone += sseFrame(finishChunk(QString("stop")));
    withDone += sseDone();
    runTerminationScenario(QList<QByteArray>() << withDone, axon::FinishReason::Stop);

    // 变体 B：只有 finish_reason，网关不发 [DONE]（宽容收尾）
    QByteArray withoutDone;
    withoutDone += sseFrame(contentChunk(QString("ok")));
    withoutDone += sseFrame(finishChunk(QString("stop")));
    runTerminationScenario(QList<QByteArray>() << withoutDone, axon::FinishReason::Stop);
}

void TstSse::p07_streamInterruptedKeepsDeltasNoBody()
{
    QByteArray payload;
    payload += sseFrame(contentChunk(QString("部分结果")));

    Scenario scenario;
    RecordingSink sink;
    runChunks(scenario, sink, QList<QByteArray>() << payload, true);

    QCOMPARE(sink.errorCount(), 1);
    QCOMPARE(sink.error().code, axon::ErrorCode::StreamInterrupted);
    QVERIFY(true == sink.error().retryable);

    // R-5：Error 不携带正文；正文只留在已收到的 delta 里
    QCOMPARE(sink.content(), QString("部分结果"));
    QVERIFY(false == sink.error().message.contains(QString("部分结果")));
    QVERIFY(false == sink.error().detail.contains(QString("部分结果")));

    // 02 §5.4：message 必须提示"以 delta 为准"
    QVERIFY(true == sink.error().message.contains(QString("delta")));
}

void TstSse::p07_badFrameToleratedUntilThreeConsecutive()
{
    // 场景 A：坏帧—好帧—坏帧—好帧 → 不失败，正文完整
    {
        QByteArray payload;
        payload += sseBadFrame();
        payload += sseFrame(contentChunk(QString("A")));
        payload += sseBadFrame();
        payload += sseFrame(contentChunk(QString("B")));
        payload += sseDone();

        Scenario scenario;
        RecordingSink sink;
        runChunks(scenario, sink, QList<QByteArray>() << payload, true);

        QCOMPARE(sink.errorCount(), 0);
        QCOMPARE(sink.content(), QString("AB"));
        QCOMPARE(sink.finishReason(), axon::FinishReason::Stop);
    }

    // 场景 B：连续 3 帧坏 → ParseError，且必须 abort 传输
    {
        QByteArray payload;
        payload += sseBadFrame();
        payload += sseBadFrame();
        payload += sseBadFrame();

        Scenario scenario;
        RecordingSink sink;
        runChunks(scenario, sink, QList<QByteArray>() << payload, true);

        QCOMPARE(sink.errorCount(), 1);
        QCOMPARE(sink.error().code, axon::ErrorCode::ParseError);
        QVERIFY(false == sink.error().retryable);
        QVERIFY(false == scenario.transport.abortedIds().isEmpty());
    }
}

void TstSse::p19_bufferAndEventLimit()
{
    // 场景 A：单个事件（data 帧）超过 1 MiB → ParseError + abort
    {
        const QString bigText(kSseLimitBytes + 4096, QChar('a'));
        const QByteArray bigFrame = sseFrame(contentChunk(bigText));
        QVERIFY(bigFrame.size() > kSseLimitBytes);

        Scenario scenario;
        RecordingSink sink;
        runChunks(scenario, sink, QList<QByteArray>() << bigFrame, true);

        QCOMPARE(sink.errorCount(), 1);
        QCOMPARE(sink.error().code, axon::ErrorCode::ParseError);
        QVERIFY(false == scenario.transport.abortedIds().isEmpty());
    }

    // 场景 B：未分帧的累积缓冲超过 1 MiB（没有任何换行）→ ParseError + abort
    {
        const QByteArray noNewline(kSseLimitBytes + 4096, 'a');

        Scenario scenario;
        RecordingSink sink;
        runChunks(scenario, sink, QList<QByteArray>() << noNewline, true);

        QCOMPARE(sink.errorCount(), 1);
        QCOMPARE(sink.error().code, axon::ErrorCode::ParseError);
        QVERIFY(false == scenario.transport.abortedIds().isEmpty());
    }
}

void TstSse::p08_toolCallsInterleavedByIndex()
{
    QByteArray payload;
    payload += sseFrame(toolCallChunk(0, QString("call_a"), QString("fs_read"), QString()));
    payload += sseFrame(toolCallChunk(0, QString(), QString(), QString("{\"path\":")));
    payload += sseFrame(toolCallChunk(1, QString("call_b"), QString("os_info"), QString()));
    payload += sseFrame(toolCallChunk(0, QString(), QString(), QString("\"C:/a.txt\"}")));
    payload += sseFrame(toolCallChunk(1, QString(), QString(), QString("{}")));
    payload += sseFrame(finishChunk(QString("tool_calls")));
    payload += sseDone();

    Scenario scenario;
    RecordingSink sink;
    runChunks(scenario, sink, QList<QByteArray>() << payload, true);

    QCOMPARE(sink.errorCount(), 0);
    QCOMPARE(sink.toolCallsCount(), 1);
    QCOMPARE(sink.finishReason(), axon::FinishReason::ToolCalls);

    const QList<axon::ToolCall> calls = sink.toolCalls();
    QCOMPARE(calls.size(), 2);

    // index 0：id 只信任首个非空值，arguments 是文本拼接（不是对象合并）
    QCOMPARE(calls.at(0).id, QString("call_a"));
    QCOMPARE(calls.at(0).name, QString("fs_read"));
    QCOMPARE(calls.at(0).argumentsJson, QString("{\"path\":\"C:/a.txt\"}"));

    // index 1：并行调用的顺序按 index 升序
    QCOMPARE(calls.at(1).id, QString("call_b"));
    QCOMPARE(calls.at(1).name, QString("os_info"));
    QCOMPARE(calls.at(1).argumentsJson, QString("{}"));
}

void TstSse::p10_rateLimitedCarriesRetryAfter()
{
    axon::testing::FakeResponse response;
    response.status = 429;
    response.headers.insert(QString("Content-Type"), QString("application/json"));
    response.headers.insert(QString("Retry-After"), QString("7"));
    response.chunks.append(errorBody(QString("rate limit exceeded"), QString("rate_limit_error")));

    Scenario scenario;
    scenario.transport.enqueueResponse(response);

    RecordingSink sink;
    scenario.provider->sendChat(scenario.makeRequest(true), &sink);
    QTRY_COMPARE(sink.terminalCount(), 1);

    QCOMPARE(sink.errorCount(), 1);
    QCOMPARE(sink.error().code, axon::ErrorCode::RateLimited);
    QCOMPARE(sink.error().httpStatus, 429);
    QCOMPARE(sink.error().retryAfterMs, 7000);
    QVERIFY(true == sink.error().retryable);
}

void TstSse::p11_authErrorBodyRedacted()
{
    // 错误体故意回显密钥：适配器必须脱敏（不得出现在 message/detail）
    axon::testing::FakeResponse response;
    response.status = 401;
    response.headers.insert(QString("Content-Type"), QString("application/json"));
    response.chunks.append(errorBody(QString::fromUtf8("Authentication Fails, key=") + QString::fromUtf8(kTestApiKey),
                                    QString("authentication_error")));

    Scenario scenario;
    scenario.transport.enqueueResponse(response);

    RecordingSink sink;
    scenario.provider->sendChat(scenario.makeRequest(true), &sink);
    QTRY_COMPARE(sink.terminalCount(), 1);

    QCOMPARE(sink.errorCount(), 1);
    QCOMPARE(sink.error().code, axon::ErrorCode::AuthFailed);
    QCOMPARE(sink.error().httpStatus, 401);
    QVERIFY(false == sink.error().message.isEmpty());
    QVERIFY(false == sink.error().message.contains(QString::fromUtf8(kTestApiKey)));
    QVERIFY(false == sink.error().detail.contains(QString::fromUtf8(kTestApiKey)));

    // 鉴权头按 02 §3.1 拼装
    QVERIFY(true == scenario.transport.hasRequest());
    QCOMPARE(scenario.transport.lastRequest().headers.value(QString("Authorization")),
             QString("Bearer ") + QString::fromUtf8(kTestApiKey));
}

void TstSse::p18_eventsQueuedAndOrdered()
{
    QByteArray payload;
    payload += sseFrame(contentChunk(QString("A")));
    payload += sseFrame(contentChunk(QString("B")));
    payload += sseFrame(contentChunk(QString("C")));
    payload += sseDone();

    Scenario scenario;
    RecordingSink sink;

    axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(payload);
    scenario.transport.enqueueResponse(response);
    scenario.provider->sendChat(scenario.makeRequest(true), &sink);

    // sendChat 内不得同步回调（队列投递语义）
    QCOMPARE(sink.terminalCount(), 0);
    QCOMPARE(sink.deltaCount(), 0);
    QCOMPARE(sink.trace().size(), 0);

    QTRY_COMPARE(sink.terminalCount(), 1);

    QCOMPARE(sink.content(), QString("ABC"));
    const QStringList expected = QStringList() << QString("started") << QString("delta")
                                               << QString("delta") << QString("delta")
                                               << QString("finished");
    QCOMPARE(sink.trace(), expected);
}

void TstSse::p18_sinkDestroyedBeforeDelivery()
{
    QByteArray payload;
    payload += sseFrame(contentChunk(QString("A")));
    payload += sseFrame(contentChunk(QString("B")));
    payload += sseDone();

    Scenario scenario;
    axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(payload);
    scenario.transport.enqueueResponse(response);

    QPointer<RecordingSink> guard(new RecordingSink());
    scenario.provider->sendChat(scenario.makeRequest(true), guard.data());

    // 立刻销毁 sink：已入队未投递的事件必须被丢弃（sink 作 context object），
    // 且后续新事件不得解引用悬空指针（要求适配器用 QPointer/destroyed() 跟踪 sink）
    delete guard.data();
    QVERIFY(true == guard.isNull());

    // 有界事件泵（不 sleep）：等传输把脚本投递完，看是否崩溃
    pumpEventLoop();

    QVERIFY(true == scenario.transport.allDeliveriesFinished());
}

void TstSse::p01_nonStreamRequestHasNoStreamOptionsAndNoStarted()
{
    // 非流式：请求体 stream=false、不带 stream_options；响应为完整 JSON
    {
        axon::testing::FakeResponse response;
        response.status = 200;
        response.headers.insert(QString("Content-Type"), QString("application/json"));
        response.chunks.append(completionBody(QString("一次性结果"), QString("stop")));

        Scenario scenario;
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        scenario.provider->sendChat(scenario.makeRequest(false), &sink);
        QTRY_COMPARE(sink.terminalCount(), 1);

        QCOMPARE(sink.errorCount(), 0);
        QCOMPARE(sink.finishReason(), axon::FinishReason::Stop);
        // R-2：非流式不发 started，但适配器仍合成一次正文增量供核心域累加
        QCOMPARE(sink.startedCount(), 0);
        QCOMPARE(sink.deltaCount(), 1);
        QCOMPARE(sink.content(), QString("一次性结果"));

        QVERIFY(true == scenario.transport.hasRequest());
        const QByteArray body = scenario.transport.lastRequest().body;
        QVERIFY(true == body.contains("\"stream\":false"));
        QVERIFY(false == body.contains("stream_options"));

        // P-01：请求体字段齐全，且"调用方没给"的采样字段一个都不出现
        const QJsonObject requestBody = lastRequestBody(scenario.transport);
        QCOMPARE(requestBody.value(QString("model")).toString(), QString::fromUtf8(kTestModel));
        QCOMPARE(requestBody.value(QString("stream")).toBool(), false);
        QVERIFY(false == requestBody.contains(QString("temperature")));
        QVERIFY(false == requestBody.contains(QString("max_tokens")));
        QVERIFY(false == requestBody.contains(QString("top_p")));
        QVERIFY(false == requestBody.contains(QString("tools")));
        QVERIFY(false == requestBody.contains(QString("tool_choice")));
        const QJsonArray requestMessages = requestBody.value(QString("messages")).toArray();
        QCOMPARE(requestMessages.size(), 1);
        QCOMPARE(requestMessages.at(0).toObject().value(QString("role")).toString(), QString("user"));
        QCOMPARE(requestMessages.at(0).toObject().value(QString("content")).toString(), QString("你好"));
    }

    // 流式：请求体 stream=true 且带 stream_options.include_usage
    {
        Scenario scenario;
        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        scenario.provider->sendChat(scenario.makeRequest(true), &sink);
        QTRY_COMPARE(sink.terminalCount(), 1);

        QVERIFY(true == scenario.transport.hasRequest());
        const QByteArray body = scenario.transport.lastRequest().body;
        QVERIFY(true == body.contains("\"stream\":true"));
        QVERIFY(true == body.contains("stream_options"));
        QVERIFY(true == body.contains("include_usage"));

        // P-01：流式请求显式带 stream_options.include_usage（02 §4.1，否则部分网关不回 usage）
        const QJsonObject streamBody = lastRequestBody(scenario.transport);
        QCOMPARE(streamBody.value(QString("stream")).toBool(), true);
        QCOMPARE(streamBody.value(QString("stream_options")).toObject()
                     .value(QString("include_usage")).toBool(), true);
    }
}

void TstSse::p12_streamingRequestJsonResponseDowngrades()
{
    // P-12（02 §5.3 第 479 行 / §2.1 第 7 条）：`stream=true` 但后端回 `application/json`
    // （网关不支持流式时常见）→ 走与非流式**同一条**降级路径：不发 onStreamStarted，
    // 解析完整响应后恰好一次 onContentDelta(全文) + onFinished，**不报错**。
    // 与 P-01/P-15 的 stream=false 用例区分：那里的"没有流"是调用方自己选的；
    // 这里是调用方要流式、后端退化，`ChatRequest::stream` 仍为 true，
    // 核心域据此照常 emit 合并后的公开 delta——本测试只锁适配器层（ILlmSink）事件。
    axon::testing::FakeResponse response;
    response.status = 200;
    response.headers.insert(QString("Content-Type"), QString("application/json"));
    // 完整 `chat.completion` 一次性到达
    response.chunks.append(completionBody(QString("降级全文"), QString("stop")));

    Scenario scenario;
    scenario.transport.enqueueResponse(response);

    RecordingSink sink;
    scenario.provider->sendChat(scenario.makeRequest(true), &sink);

    // 请求本身仍按流式发出（降级只发生在响应侧）
    QVERIFY(true == scenario.transport.hasRequest());
    const QJsonObject requestJson =
        QJsonDocument::fromJson(scenario.transport.lastRequest().body).object();
    QVERIFY(false == requestJson.isEmpty());
    QCOMPARE(requestJson.value(QString("stream")).toBool(), true);
    QVERIFY(true == requestJson.contains(QString("stream_options")));

    QTRY_COMPARE(sink.terminalCount(), 1);

    QCOMPARE(sink.errorCount(), 0);
    QCOMPARE(sink.cancelledCount(), 0);
    // 降级路径没有流，不得发 onStreamStarted
    QCOMPARE(sink.startedCount(), 0);
    // 恰好一次合成增量，内容即全文
    QCOMPARE(sink.deltaCount(), 1);
    QCOMPARE(sink.content(), QString("降级全文"));
    // 事件序列严格为 delta → finished，其间无其他事件
    QCOMPARE(sink.trace().join(QString(",")), QString("delta,finished"));
    // 结束原因与用量与非流式同源（同一份 JSON→事件转换）
    QCOMPARE(sink.finishReason(), axon::FinishReason::Stop);
    QCOMPARE(sink.usage().promptTokens, 10);
    QCOMPARE(sink.usage().completionTokens, 5);
    QCOMPARE(sink.usage().totalTokens, 15);
}

void TstSse::p02_baseUrlNormalization()
{
    // P-02（02 §3.4）：baseUrl 规范化 —— 去首尾空白、去掉末尾所有 `/`、必要时补
    // `/chat/completions`、**不自动补 `/v1`**；明文 http 只允许本机。
    struct UrlCase
    {
        QString configured;   ///< 配置里的 baseUrl
        QString expected;     ///< 期望的实际请求 URL
    };

    QList<UrlCase> validCases;
    validCases.append(UrlCase{QString("https://api.deepseek.com"),
                              QString("https://api.deepseek.com/chat/completions")});
    validCases.append(UrlCase{QString("https://api.deepseek.com/v1/"),
                              QString("https://api.deepseek.com/v1/chat/completions")});
    validCases.append(UrlCase{QString("http://127.0.0.1:11434/v1"),
                              QString("http://127.0.0.1:11434/v1/chat/completions")});
    validCases.append(UrlCase{QString("http://localhost:1234/v1"),
                              QString("http://localhost:1234/v1/chat/completions")});
    validCases.append(UrlCase{QString("https://gw.example.com/chat/completions"),
                              QString("https://gw.example.com/chat/completions")});
    // 首尾空白 + 多个末尾斜杠：都按 3.4 清理
    validCases.append(UrlCase{QString("  https://api.deepseek.com/v1///  "),
                              QString("https://api.deepseek.com/v1/chat/completions")});

    for (int index = 0; index < validCases.size(); ++index)
    {
        axon::ProviderConfig config = makeProviderConfig();
        config.baseUrl = validCases.at(index).configured;

        Scenario scenario(config);
        QVERIFY(nullptr != scenario.provider.data());

        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
        QVERIFY(0 < id);
        QTRY_COMPARE(sink.terminalCount(), 1);

        QCOMPARE(scenario.transport.requestCount(), 1);
        QVERIFY2(scenario.transport.lastRequest().url.toString() == validCases.at(index).expected,
                 qPrintable(QString("配置值：") + validCases.at(index).configured));
    }

    // 非法配置：适配器**拒绝受理**（02 §2.2「sendChat 只做校验与登记」/ LlmProvider.h 端口约定），
    // 返回 0、不发请求、不回调；`ConfigInvalidValue` + `fieldPath="provider.baseUrl"` 由核心域按返回值报。
    QList<QString> invalidCases;
    invalidCases.append(QString("ftp://api.deepseek.com"));   // 非法 scheme
    invalidCases.append(QString("http://api.deepseek.com"));  // 远程明文 http：防密钥明文外发
    invalidCases.append(QString("api.deepseek.com"));         // 缺 scheme

    for (int index = 0; index < invalidCases.size(); ++index)
    {
        axon::ProviderConfig config = makeProviderConfig();
        config.baseUrl = invalidCases.at(index);

        Scenario scenario(config);
        // 工厂只负责装配，不做配置校验（否则没有渠道把错误告诉调用方）
        QVERIFY(nullptr != scenario.provider.data());

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
        QVERIFY2(quint64(0) == id, qPrintable(QString("非法 baseUrl 必须被拒绝：") + invalidCases.at(index)));
        QCOMPARE(scenario.transport.requestCount(), 0);

        pumpEventLoop();
        QCOMPARE(sink.terminalCount(), 0);   // 返回 0 时端口约定不回调任何事件
    }
}

void TstSse::p03_authorizationHeaderAndOverride()
{
    // P-03（02 §4.1 鉴权 / §4.3 密钥）：鉴权头。
    // 1) 有 key → `Authorization: Bearer <apiKey>`
    {
        Scenario scenario;
        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
        QVERIFY(0 < id);
        QTRY_COMPARE(sink.terminalCount(), 1);

        const QMap<QString, QString> headers = scenario.transport.lastRequest().headers;
        QCOMPARE(headers.value(QString("Authorization")),
                 QString("Bearer ") + QString::fromUtf8(kTestApiKey));
    }

    // 2) `extraHeaders` 同名覆盖（自建网关常自带鉴权头）：以配置为准，不再拼 Bearer
    {
        axon::ProviderConfig config = makeProviderConfig();
        config.extraHeaders.insert(QString("Authorization"), QString("Bearer gateway-override"));

        Scenario scenario(config);
        QVERIFY(nullptr != scenario.provider.data());

        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
        QVERIFY(0 < id);
        QTRY_COMPARE(sink.terminalCount(), 1);

        const QMap<QString, QString> headers = scenario.transport.lastRequest().headers;
        QCOMPARE(headers.value(QString("Authorization")), QString("Bearer gateway-override"));
        QVERIFY(false == headers.value(QString("Authorization")).contains(QString::fromUtf8(kTestApiKey)));
    }

    // 3) 无 key → 拒绝受理、**不发请求**（`ConfigMissingApiKey` 由核心域报，02 §4.3）
    {
        axon::ProviderConfig config = makeProviderConfig();
        config.setApiKey(QString());

        Scenario scenario(config);
        QVERIFY(nullptr != scenario.provider.data());

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
        QCOMPARE(id, quint64(0));
        QCOMPARE(scenario.transport.requestCount(), 0);

        pumpEventLoop();
        QCOMPARE(sink.terminalCount(), 0);
    }
}

void TstSse::p13_cancelAbortsAndCancelledOnce()
{
    // P-13（02 §8.3）：cancel() 后假传输 abort 被调用，终态 onCancelled 且仅一次。
    // 脚本：先给一帧正文让流确定已开始，然后保持静默（模拟长回答还没结束）。
    Scenario scenario;
    axon::testing::FakeResponse response =
        axon::testing::FakeResponse::sseFromPayload(sseFrame(contentChunk(QString("前半"))));
    response.finishAfterChunks = false;
    scenario.transport.enqueueResponse(response);

    RecordingSink sink;
    const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
    QVERIFY(0 < id);
    QTRY_COMPARE(sink.deltaCount(), 1);   // 流已开始，请求仍在途

    scenario.provider->cancel(id);
    QTRY_COMPARE(sink.cancelledCount(), 1);

    QCOMPARE(sink.terminalCount(), 1);    // 终态唯一
    QCOMPARE(sink.errorCount(), 0);       // 取消不是错误（01 §3.4）
    QCOMPARE(scenario.transport.abortedIds().size(), 1);

    // 幂等：对已取消（已结束）的 id 再 cancel 是空操作，不得产生第二次 abort/终态
    scenario.provider->cancel(id);
    QCOMPARE(scenario.transport.abortedIds().size(), 1);

    pumpEventLoop();
    QCOMPARE(sink.terminalCount(), 1);
    QCOMPARE(sink.cancelledCount(), 1);
}

void TstSse::p14_idleTimeoutAborts()
{
    // P-14（02 §7.3）：空闲超时。`streamIdleTimeoutMs` 字段范围是 1000–600000，
    // 因此取合法下限 1000 ms（02 §8.3 的原稿 50 ms 越界，已同步修订）。
    axon::ProviderConfig config = makeProviderConfig();
    config.streamIdleTimeoutMs = kTestIdleTimeoutMs;

    Scenario scenario(config);
    QVERIFY(nullptr != scenario.provider.data());

    // 响应头先到（流已建立），之后服务端**不再说任何话**：客户端必须自己发现空闲
    axon::testing::FakeResponse response;
    response.status = 200;
    response.headers.insert(QString("Content-Type"), QString("text/event-stream"));
    response.finishAfterChunks = false;
    scenario.transport.enqueueResponse(response);

    RecordingSink sink;
    const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
    QVERIFY(0 < id);

    QTRY_COMPARE(sink.terminalCount(), 1);

    QCOMPARE(sink.errorCount(), 1);
    QCOMPARE(sink.error().code, axon::ErrorCode::Timeout);
    QCOMPARE(sink.error().detail, QString("idle"));       // 02 §7.3：detail 标注超时类别
    QCOMPARE(sink.error().retryable, true);               // 02 §7.1：Timeout 可重试
    QCOMPARE(scenario.transport.abortedIds().size(), 1);  // 超时必须真的断连
}

void TstSse::p15_nonStreamSuccessFullUsage()
{
    // P-15（02 §2.1 第 7 条、§3.3）：stream=false 成功路径 —— 恰好一次全文增量 + 一次 finished，
    // usage 五个字段（prompt / completion / total / 缓存命中 / 思维链）全部正确解析。
    axon::testing::FakeResponse response;
    response.status = 200;
    response.headers.insert(QString("Content-Type"), QString("application/json"));
    response.chunks.append(completionBody(QString("全文"), QString("length")));

    Scenario scenario;
    scenario.transport.enqueueResponse(response);

    RecordingSink sink;
    const quint64 id = scenario.provider->sendChat(scenario.makeRequest(false), &sink);
    QVERIFY(0 < id);
    QTRY_COMPARE(sink.terminalCount(), 1);

    QCOMPARE(sink.errorCount(), 0);
    QCOMPARE(sink.startedCount(), 0);           // 非流式没有流
    QCOMPARE(sink.deltaCount(), 1);              // 恰好一次合成增量
    QCOMPARE(sink.content(), QString("全文"));
    QCOMPARE(sink.finishReason(), axon::FinishReason::Length);

    QCOMPARE(sink.usage().promptTokens, 10);
    QCOMPARE(sink.usage().completionTokens, 5);
    QCOMPARE(sink.usage().totalTokens, 15);
    QCOMPARE(sink.usage().cachedTokens, 4);      // prompt_cache_hit_tokens 别名
    QCOMPARE(sink.usage().reasoningTokens, 2);   // completion_tokens_details.reasoning_tokens
}

void TstSse::p16_crossThreadSendChatRejected()
{
    // P-16（02 §2.3 / LlmProvider.h 端口文档）：跨线程 sendChat 属使用方误用。
    // 适配器侧契约：返回 0、不发请求、不回调 sink、记中文 warning（文本不断言，避免与脱敏口径耦合）；
    // 核心域据返回值以 `ConfigInvalid` 失败该请求（本测试不造核心域）。
    //
    // Debug 构建下 02 §2.3 允许适配器 Q_ASSERT 直接中止进程，同进程无法断言；
    // 故本用例只在 Release 语义（QT_NO_DEBUG）执行，Debug 构建 QSKIP（用例存在，不是延后）。
#ifdef QT_NO_DEBUG
    Scenario scenario;
    axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
    scenario.transport.enqueueResponse(response);

    RecordingSink sink;
    CrossThreadSender sender(scenario.provider.data(), scenario.makeRequest(true), &sink);
    sender.start();
    QVERIFY(true == sender.wait(5000));           // 线程只做一次调用，join 确定性收尾（非 sleep 轮询）

    QCOMPARE(sender.result(), quint64(0));        // 拒绝受理
    QCOMPARE(scenario.transport.requestCount(), 0);   // 判定发生在 post 之前

    pumpEventLoop();
    QCOMPARE(sink.terminalCount(), 0);            // 不回调 sink
    QCOMPARE(sink.startedCount(), 0);
#else
    QSKIP("Debug 构建按 02 §2.3 / LlmProvider.h 允许 Q_ASSERT 中止；线程误用行为在 Release 语义下验证");
#endif
}

void TstSse::p17_reasoningContentEchoedWithTools()
{
    // P-17（02 §4.2 第 3 条、§6.5）：带 tools 时历史必须回传 reasoning_content，否则服务端 400；
    // 不带 tools 时不发该键（避免第三方网关把未知消息字段当参数错误）。
    // 1) 带 tools：assistant 历史带思维链 + tool_calls，后接配对的 tool 消息
    {
        Scenario scenario;

        axon::ChatMessage assistantMessage;
        assistantMessage.role = axon::MessageRole::Assistant;
        assistantMessage.content = QString();                 // 纯工具调用：正文为空
        assistantMessage.reasoningContent = QString("先确认路径，再调用工具");
        axon::ToolCall call;
        call.id = QString("call_1");
        call.name = QString("fs_read");
        call.argumentsJson = QString("{\"path\":\"a.txt\"}");
        assistantMessage.toolCalls.append(call);

        axon::ChatMessage toolMessage;
        toolMessage.role = axon::MessageRole::Tool;
        toolMessage.toolCallId = QString("call_1");
        toolMessage.content = QString("文件内容");

        axon::ToolSpec spec;
        spec.name = QString("fs_read");
        spec.description = QString("读取工作区内的文本文件");
        QJsonObject parameters;
        parameters.insert(QString("type"), QString("object"));
        parameters.insert(QString("properties"), QJsonObject());
        spec.parameters = parameters;

        axon::ChatRequest request = scenario.makeRequest(true);
        request.messages.append(assistantMessage);
        request.messages.append(toolMessage);
        request.tools.append(spec);

        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(request, &sink);
        QVERIFY(0 < id);
        QTRY_COMPARE(sink.terminalCount(), 1);
        QCOMPARE(sink.errorCount(), 0);   // 消息配对合法：不该被本地校验拦下

        const QJsonArray messages = lastRequestBody(scenario.transport).value(QString("messages")).toArray();
        QCOMPARE(messages.size(), 3);
        const QJsonObject assistantJson = messages.at(1).toObject();
        QCOMPARE(assistantJson.value(QString("role")).toString(), QString("assistant"));
        QCOMPARE(assistantJson.value(QString("reasoning_content")).toString(),
                 QString("先确认路径，再调用工具"));
        QCOMPARE(messages.at(2).toObject().value(QString("tool_call_id")).toString(), QString("call_1"));
    }

    // 2) 不带 tools：同一条 assistant 历史**不发** reasoning_content 键
    {
        Scenario scenario;

        axon::ChatMessage assistantMessage;
        assistantMessage.role = axon::MessageRole::Assistant;
        assistantMessage.content = QString("答案");
        assistantMessage.reasoningContent = QString("不该出现在请求体里");

        axon::ChatRequest request = scenario.makeRequest(true);
        request.messages.append(assistantMessage);

        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(request, &sink);
        QVERIFY(0 < id);
        QTRY_COMPARE(sink.terminalCount(), 1);

        const QJsonObject requestBody = lastRequestBody(scenario.transport);
        const QJsonArray messages = requestBody.value(QString("messages")).toArray();
        QCOMPARE(messages.size(), 2);
        QVERIFY(false == messages.at(1).toObject().contains(QString("reasoning_content")));
        QVERIFY(false == requestBody.contains(QString("tools")));
    }
}

void TstSse::p20_extraBodyPassthrough()
{
    // P-20（02 §3.2 规则 4、§4.1）：extraBody 合并由**核心域**完成（配置打底 → 用户顶层键浅覆盖），
    // 适配器只把 `ChatRequest::extraBody` 原样并入请求体顶层：不二次合并、不套娃、不碰厂商字段。
    // 1) 已合并的结果：预设 thinking 被同名键覆盖为 enabled，非同名键 top_k 并存
    {
        axon::ProviderConfig config = makeProviderConfig();
        QJsonObject presetThinking;
        presetThinking.insert(QString("type"), QString("disabled"));   // Config::deepSeekDefaults() 的预设
        config.extraBody.insert(QString("thinking"), presetThinking);

        Scenario scenario(config);
        QVERIFY(nullptr != scenario.provider.data());

        QJsonObject userThinking;
        userThinking.insert(QString("type"), QString("enabled"));      // 用户同名键覆盖预设
        axon::ChatRequest request = scenario.makeRequest(true);
        request.extraBody.insert(QString("thinking"), userThinking);
        request.extraBody.insert(QString("top_k"), 7);                 // 非同名键并存

        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(request, &sink);
        QVERIFY(0 < id);
        QTRY_COMPARE(sink.terminalCount(), 1);

        const QJsonObject requestBody = lastRequestBody(scenario.transport);
        QCOMPARE(requestBody.value(QString("thinking")).toObject().value(QString("type")).toString(),
                 QString("enabled"));
        QCOMPARE(requestBody.value(QString("top_k")).toInt(), 7);
        QVERIFY(false == requestBody.contains(QString("extraBody")));    // 不套娃
        QVERIFY(false == requestBody.contains(QString("extra_body")));
    }

    // 2) 适配器不二次合并：请求 extraBody 为空时，配置里的 extraBody 不得自行进请求体
    //    （合并是核心域职责；适配器再做一次会盖掉用户的覆盖值）
    {
        axon::ProviderConfig config = makeProviderConfig();
        QJsonObject presetThinking;
        presetThinking.insert(QString("type"), QString("disabled"));
        config.extraBody.insert(QString("thinking"), presetThinking);

        Scenario scenario(config);
        QVERIFY(nullptr != scenario.provider.data());

        axon::testing::FakeResponse response = axon::testing::FakeResponse::sseFromPayload(sseDone());
        scenario.transport.enqueueResponse(response);

        RecordingSink sink;
        const quint64 id = scenario.provider->sendChat(scenario.makeRequest(true), &sink);
        QVERIFY(0 < id);
        QTRY_COMPARE(sink.terminalCount(), 1);

        QVERIFY(false == lastRequestBody(scenario.transport).contains(QString("thinking")));
    }
}

QTEST_GUILESS_MAIN(TstSse)
#include "tst_sse.moc"
