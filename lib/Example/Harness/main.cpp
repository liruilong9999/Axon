/**
 * @file   main.cpp
 * @brief  Harness 示例：默认离线自检（公开端口实现的假 provider + 本地工具），`--live` 走真实网络。
 *
 * 设计依据：docs/design_zh.md §6.4/§9.3、02 分册 §2（ILlmSink）、04 分册 §2/§5、
 * 主文档 §10.1（Harness 离线闭环）、AGENTS.md §9。
 *
 * 两种模式：
 * - **离线自检（默认）**：不联网、无需密钥。用公开端口 `axon::LlmProvider` 实现一个按轮
 *   投递事件的假 provider，用公开端口 `axon::Tool` 实现 `local_echo`，经
 *   `Client::createWithProvider` 注入，跑通"两轮对话 + 工具调用一次 + 最终文本非空"。
 *   事件投递一律 `QMetaObject::invokeMethod(context=sink, Qt::QueuedConnection)`，
 *   与真实适配器的线程语义一致；sink 先析构时未投递事件由 Qt 丢弃，不会回调野指针。
 * - **在线联调（`--live <config.json>`）**：`loadExampleConfig` + `applyEnvironmentOverrides`
 *   + `Client::create` 走真实 HTTP；环境变量没有密钥时只打印中文提示并退出 0（不算失败）。
 *
 * 本示例**不依赖 QtTest 与测试假件**，全部用公开头实现，可在无网络环境验证流式 + 工具闭环。
 *
 * 未编译验证（仓库无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <QtCore/QAtomicInt>
#include <QtCore/QCoreApplication>
#include <QtCore/QDebug>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QList>
#include <QtCore/QMetaObject>
#include <QtCore/QScopedPointer>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtCore/QTimer>
#include <QtCore/QtGlobal>

#include <Axon/Client.h>
#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/LlmProvider.h>
#include <Axon/Request.h>
#include <Axon/Session.h>
#include <Axon/Tool.h>
#include <Axon/Types.h>

#include "ExampleConfig.h"

namespace {

/// 离线自检的事件循环兜底超时（毫秒）：实现异常时也能退出并返回非 0
const int kOfflineTimeoutMs = 5000;

/// 在线联调的事件循环兜底超时（毫秒）：真实网络较慢，给足时间
const int kLiveTimeoutMs = 120000;

/// 日志前缀的模块名（中文日志 `[example.harness] 描述`）
const char *const kModule = "example.harness";

/// 离线本地工具名（与 LocalEchoTool::name() 一致）
const char *const kToolName = "local_echo";

/**
 * @brief 以 `[example.harness] 中文描述` 打印信息级日志。
 * @param message 中文描述（调用方保证已脱敏）
 */
void logInfo(const QString &message)
{
    qInfo().noquote() << QString("[%1] %2").arg(QString::fromLatin1(kModule), message);
}

/**
 * @brief 以 `[example.harness] 中文描述` 打印告警级日志。
 * @param message 中文描述（调用方保证已脱敏）
 */
void logWarning(const QString &message)
{
    qWarning().noquote() << QString("[%1] %2").arg(QString::fromLatin1(kModule), message);
}

/**
 * @brief 把错误值对象拼成便于展示的中文文本（不含密钥与正文）。
 * @param error 错误值对象
 * @return `message`；`fieldPath` 非空时追加字段路径
 */
QString describeError(const axon::Error &error)
{
    if (true == error.fieldPath.isEmpty())
    {
        return error.message;
    }
    return QString("%1（字段：%2）").arg(error.message, error.fieldPath);
}

/**
 * @brief 把结束原因枚举转成日志用名称（保留英文术语，便于对照协议）。
 * @param reason 结束原因
 * @return 英文枚举名；未知值返回 `Unknown`
 */
QString finishReasonName(axon::FinishReason reason)
{
    switch (reason)
    {
    // 正常结束
    case axon::FinishReason::Stop:
        return QString("Stop");
    // 达到输出上限
    case axon::FinishReason::Length:
        return QString("Length");
    // 模型要求调用工具
    case axon::FinishReason::ToolCalls:
        return QString("ToolCalls");
    // 内容被安全过滤
    case axon::FinishReason::ContentFilter:
        return QString("ContentFilter");
    // 系统资源不足
    case axon::FinishReason::InsufficientResource:
        return QString("InsufficientResource");
    // 服务端中止
    case axon::FinishReason::Aborted:
        return QString("Aborted");
    // 未识别或缺失
    case axon::FinishReason::Unknown:
    default:
        return QString("Unknown");
    }
}

/**
 * @brief 离线自检用的本地工具：把 `text` 参数原样回显。
 *
 * 线程：`execute()` 由库在工具线程调用；本实现只用值类型 + 原子计数，
 * 不碰 QObject、不访问外部状态，符合 Tool 端口契约。
 */
class LocalEchoTool final : public axon::Tool
{
public:
    /// 构造：执行计数清零
    LocalEchoTool()
        : m_executionCount(0)
    {
    }

    /// 析构（纯虚接口，允许内联）
    ~LocalEchoTool() override = default;

    /// 工具名（与 Client::setToolEnabled 使用的名字一致）
    QString name() const override
    {
        return QString::fromLatin1(kToolName);
    }

    /// 给模型看的一句话说明
    QString description() const override
    {
        return QString("把输入文本原样回显（离线自检用，无副作用）");
    }

    /**
     * @brief 参数 Schema：`{"type":"object","properties":{"text":{"type":"string"}},"required":["text"]}`
     * @return Schema 对象（不得为空对象）
     */
    QJsonObject parametersSchema() const override
    {
        QJsonObject textProperty;  ///< `text` 字段的 Schema
        textProperty.insert(QString("type"), QString("string"));
        textProperty.insert(QString("description"), QString("要回显的文本"));

        QJsonObject properties;  ///< 顶层 properties
        properties.insert(QString("text"), textProperty);

        QJsonArray required;  ///< 必填字段列表
        required.append(QString("text"));

        QJsonObject schema;  ///< 工具参数 Schema
        schema.insert(QString("type"), QString("object"));
        schema.insert(QString("properties"), properties);
        schema.insert(QString("required"), required);
        return schema;
    }

    /**
     * @brief 执行工具：校验并回显 `text`。
     * @param[in]  arguments 已通过 Schema 校验的参数
     * @param[in]  context   执行上下文（本工具不使用）
     * @param[out] result    成功时写入回显文本
     * @param[out] error     失败时写入 ToolInvalidArguments
     * @return true 成功；false 参数非法
     */
    bool execute(const QJsonObject &arguments, axon::ToolContext &context, axon::ToolResult *pResult,
                 axon::Error *pError) override
    {
        Q_UNUSED(context);

        // 库始终传入两个出参；防御性判空，避免示例在误用时崩溃
        if ((nullptr == pResult) || (nullptr == pError))
        {
            return false;
        }
        *pError = axon::Error();

        const QJsonValue textValue = arguments.value(QString("text"));  ///< 待回显的文本参数
        if (false == textValue.isString())
        {
            pError->code = axon::ErrorCode::ToolInvalidArguments;
            pError->message = QString("local_echo 需要字符串参数 text");
            return false;
        }

        // 工具线程侧只改原子计数与出参，不碰 QObject
        m_executionCount.fetchAndAddOrdered(1);
        pResult->text = QString("local_echo：") + textValue.toString();
        return true;
    }

    /**
     * @brief 已执行次数（跨线程读取，acquire 语义）。
     * @return 执行次数
     */
    int executionCount() const
    {
        return m_executionCount.loadAcquire();
    }

private:
    QAtomicInt m_executionCount;  ///< 执行次数（工具线程写、Client 线程读）
};

/**
 * @brief 离线自检用的假协议实现（实现公开端口 `axon::LlmProvider`）。
 *
 * 按轮投递（第一轮工具调用、第二轮最终文本），与真实适配器的"异步 + 队列投递"语义一致：
 * - 每个事件都用 `QMetaObject::invokeMethod(context=sink, Qt::QueuedConnection)`，
 *   即使当前线程就是 sink 所在线程也排队，保证 `sendChat()` 返回后才回调；
 * - sink 作为 context object：其先析构时未投递事件被 Qt 自动丢弃；
 * - `cancel()` 置位并投递 `onCancelled()`；已排队的事件会在 lambda 里看到取消标记后丢弃，
 *   保证终态唯一（与 02/04 分册契约一致）。
 */
class OfflineProvider final : public axon::LlmProvider
{
public:
    /// 构造：请求标识从 1 开始、发送计数清零
    OfflineProvider()
        : m_nextId(1)
        , m_sendCount(0)
    {
    }

    /// 析构（纯虚接口，允许内联；本类不持有 sink）
    ~OfflineProvider() override = default;

    /**
     * @brief 发起一轮对话：第 1 轮投递工具调用，其后投递最终文本。
     * @param[in] request 请求值对象（离线模式不读取内容）
     * @param[in] pSink   事件接收方（Request 的私有实现；非空）
     * @return 请求标识（>0）；`pSink` 为空时返回 0（拒绝受理）
     */
    quint64 sendChat(const axon::ChatRequest &request, axon::ILlmSink *pSink) override
    {
        Q_UNUSED(request);

        if (nullptr == pSink)
        {
            return 0;
        }

        const quint64 requestId = m_nextId;  ///< 本次请求标识
        ++m_nextId;
        ++m_sendCount;
        m_sinks.insert(requestId, pSink);
        m_cancelled.remove(requestId);

        // 第一轮：模型要求调用 local_echo；第二轮：工具结果回填后的最终答复
        if (1 == m_sendCount)
        {
            postToolRound(pSink, requestId);
        }
        else
        {
            postFinalRound(pSink, requestId);
        }
        return requestId;
    }

    /**
     * @brief 取消请求：置位并投递 `onCancelled()`（已排队事件在 lambda 内丢弃）。
     * @param[in] requestId 请求标识；未知或已结束的 id 为幂等空操作
     */
    void cancel(quint64 requestId) override
    {
        if (false == m_sinks.contains(requestId))
        {
            return;
        }
        m_cancelled.insert(requestId);
        axon::ILlmSink *pSink = m_sinks.take(requestId);  ///< 被取消请求的事件接收方
        if (nullptr == pSink)
        {
            return;
        }
        QMetaObject::invokeMethod(pSink, [pSink]()
        {
            pSink->onCancelled();
        }, Qt::QueuedConnection);
    }

    /**
     * @brief 已受理的轮数（离线自检断言"两轮"用）。
     * @return sendChat 被调用的次数
     */
    int sendChatCount() const
    {
        return m_sendCount;
    }

private:
    /**
     * @brief 第一轮事件：一条 `local_echo` 工具调用 + `ToolCalls` 终态。
     * @param[in] pSink     事件接收方（context object）
     * @param[in] requestId 请求标识（取消标记键）
     */
    void postToolRound(axon::ILlmSink *pSink, quint64 requestId)
    {
        // 1) 工具调用（先于终态；argumentsJson 为字符串形态的 JSON）
        QMetaObject::invokeMethod(pSink, [this, pSink, requestId]()
        {
            if (true == m_cancelled.contains(requestId))
            {
                return;
            }
            axon::ToolCall call;  ///< 一条 local_echo 调用
            call.id = QString("call-1");
            call.name = QString::fromLatin1(kToolName);
            call.argumentsJson = QString("{\"text\":\"离线自检\"}");
            QList<axon::ToolCall> calls;  ///< 本轮聚合后的工具调用
            calls.append(call);
            pSink->onToolCalls(calls);
        }, Qt::QueuedConnection);

        // 2) 本轮终态：FinishReason::ToolCalls 触发核心域进入工具循环
        QMetaObject::invokeMethod(pSink, [this, pSink, requestId]()
        {
            if (true == m_cancelled.contains(requestId))
            {
                return;
            }
            m_sinks.remove(requestId);
            pSink->onFinished(axon::FinishReason::ToolCalls, axon::TokenUsage());
        }, Qt::QueuedConnection);
    }

    /**
     * @brief 第二轮事件：最终正文增量 + `Stop` 终态。
     * @param[in] pSink     事件接收方（context object）
     * @param[in] requestId 请求标识（取消标记键）
     */
    void postFinalRound(axon::ILlmSink *pSink, quint64 requestId)
    {
        // 1) 正文增量（恰好一次，拼接后为"离线自检完成"）
        QMetaObject::invokeMethod(pSink, [this, pSink, requestId]()
        {
            if (true == m_cancelled.contains(requestId))
            {
                return;
            }
            pSink->onContentDelta(QString("离线自检完成"));
        }, Qt::QueuedConnection);

        // 2) 成功终态
        QMetaObject::invokeMethod(pSink, [this, pSink, requestId]()
        {
            if (true == m_cancelled.contains(requestId))
            {
                return;
            }
            m_sinks.remove(requestId);
            pSink->onFinished(axon::FinishReason::Stop, axon::TokenUsage());
        }, Qt::QueuedConnection);
    }

    QHash<quint64, axon::ILlmSink *> m_sinks;  ///< 在途请求 → sink（非拥有；随取消/终态移除）
    QSet<quint64> m_cancelled;                ///< 已取消请求标识（迟到的已排队事件据此丢弃）
    quint64 m_nextId;                         ///< 下一个请求标识
    int m_sendCount;                          ///< 已受理轮数
};

/**
 * @brief 离线自检：两轮对话 + 工具调用一次的闭环，成功返回 0、失败返回 1。
 * @return 进程退出码
 */
int runOffline()
{
    logInfo(QString("离线自检模式：不联网、无需密钥（加 --live <config.json> 走真实网络）"));

    // 离线模式不需要真实后端；用 DeepSeek 预设作为值对象基底（不会被网络使用）。
    // 占位密钥：核心域在首次请求前会本地拦截空密钥（R-3），与 Tests 的 makeConfig() 同一口径；
    // 该值不会发给任何网络，也不打印。
    axon::Config config = axon::Config::deepSeekDefaults();
    config.provider.setApiKey(QString("sk-offline-placeholder"));

    // 声明顺序：provider/tool 先构造 → client 先析构，保证 provider/tool 活得更久
    OfflineProvider offlineProvider;  ///< 假协议实现
    LocalEchoTool echoTool;           ///< 本地回显工具

    axon::Error error;  ///< 创建/注册失败原因
    QScopedPointer<axon::Client> client(
        axon::Client::createWithProvider(config, &offlineProvider, nullptr, &error));
    if (true == client.isNull())
    {
        logWarning(QString("创建 Client 失败：%1").arg(describeError(error)));
        return 1;
    }

    // 注册并启用本地工具（工具默认全关，必须显式启用）
    if (false == client->registerTool(&echoTool, &error))
    {
        logWarning(QString("注册本地工具失败：%1").arg(describeError(error)));
        return 1;
    }
    if (false == client->setToolEnabled(QString::fromLatin1(kToolName), true))
    {
        logWarning(QString("启用本地工具 %1 失败").arg(QString::fromLatin1(kToolName)));
        return 1;
    }

    axon::Session *pSession = client->createSession(nullptr);  ///< 会话（随 Client 释放）
    if (nullptr == pSession)
    {
        logWarning(QString("创建会话失败（线程误用或 Client 正在析构）"));
        return 1;
    }

    // 运行期状态：全部由信号槽在同线程更新
    bool timedOut = false;        ///< 兜底超时是否命中
    bool failed = false;          ///< 是否收到 failed 终态
    bool cancelled = false;       ///< 是否收到 cancelled 终态
    bool finished = false;        ///< 是否收到 finished 终态
    int finishedCount = 0;        ///< finished 次数（断言恰 1 次）
    int toolStartedCount = 0;     ///< toolCallStarted 次数
    int toolFinishedCount = 0;    ///< toolCallFinished 次数
    int finalToolRounds = 0;      ///< 最终 toolRounds（断言 1 轮工具往返）
    QString finalText;            ///< 已收到的正文（delta 拼接）
    QString toolResultText;       ///< 工具执行结果文本（断言非空）

    axon::Request *pRequest = pSession->send(QString("离线自检"));  ///< 一次请求
    if (nullptr == pRequest)
    {
        logWarning(QString("发起请求失败（参数非法或线程误用）"));
        return 1;
    }

    // 连接 7 个公开信号；接收者上下文用 Client（生命周期覆盖整个请求）
    QObject::connect(pRequest, &axon::Request::started, client.data(), [&]()
    {
        logInfo(QString("事件 started：请求已受理"));
    });
    QObject::connect(pRequest, &axon::Request::delta, client.data(),
                     [&](const QString &text)
    {
        finalText.append(text);
        logInfo(QString("事件 delta：%1").arg(text));
    });
    QObject::connect(pRequest, &axon::Request::toolCallStarted, client.data(),
                     [&](const QString &callId, const QString &toolName)
    {
        ++toolStartedCount;
        logInfo(QString("事件 toolCallStarted：callId=%1 tool=%2").arg(callId, toolName));
    });
    QObject::connect(pRequest, &axon::Request::toolCallFinished, client.data(),
                     [&](const QString &callId, const axon::ToolResult &result,
                         const axon::Error &toolError)
    {
        ++toolFinishedCount;
        if (true == toolError.isError())
        {
            logWarning(QString("事件 toolCallFinished：callId=%1 失败：%2")
                           .arg(callId, describeError(toolError)));
            return;
        }
        toolResultText = result.text;
        logInfo(QString("事件 toolCallFinished：callId=%1 成功，结果=%2").arg(callId, result.text));
    });
    QObject::connect(pRequest, &axon::Request::finished, client.data(),
                     [&](const axon::Response &response)
    {
        finished = true;
        ++finishedCount;
        finalToolRounds = response.toolRounds;
        if (false == response.message.content.isEmpty())
        {
            // 终态自带完整正文；比 delta 拼接更权威，作为断言依据
            finalText = response.message.content;
        }
        logInfo(QString("事件 finished：finishReason=%1 toolRounds=%2 正文长度=%3")
                    .arg(finishReasonName(response.finishReason))
                    .arg(response.toolRounds)
                    .arg(response.message.content.size()));
        QCoreApplication::quit();
    });
    QObject::connect(pRequest, &axon::Request::failed, client.data(),
                     [&](const axon::Error &requestError)
    {
        failed = true;
        logWarning(QString("事件 failed：%1").arg(describeError(requestError)));
        QCoreApplication::quit();
    });
    QObject::connect(pRequest, &axon::Request::cancelled, client.data(), [&]()
    {
        cancelled = true;
        logWarning(QString("事件 cancelled：请求被取消"));
        QCoreApplication::quit();
    });

    // 兜底：实现异常时不让示例永久挂起
    QTimer::singleShot(kOfflineTimeoutMs, QCoreApplication::instance(), [&]()
    {
        timedOut = true;
        logWarning(QString("离线自检超时（%1 ms）：强制退出").arg(kOfflineTimeoutMs));
        QCoreApplication::quit();
    });

    QCoreApplication::exec();

    // 断言"两轮完成 + 工具执行一次 + 最终文本非空 + 终态唯一"
    const bool twoRounds = (2 == offlineProvider.sendChatCount());
    const bool toolOnce = (1 == echoTool.executionCount());
    const bool textOk = (false == finalText.isEmpty());
    const bool terminalOk = ((true == finished) && (false == failed) && (false == cancelled)
                             && (false == timedOut) && (1 == finishedCount));
    const bool toolEventsOk = ((1 == toolStartedCount) && (1 == toolFinishedCount));
    const bool roundsOk = (1 == finalToolRounds);
    const bool resultOk = (false == toolResultText.isEmpty());

    if (false == (twoRounds && toolOnce && textOk && terminalOk && toolEventsOk && roundsOk
                  && resultOk))
    {
        logWarning(QString("离线自检失败：两轮=%1 工具执行=%2 文本非空=%3 终态唯一=%4 "
                           "工具事件=%5 toolRounds=%6 工具结果=%7")
                       .arg(twoRounds ? QString("是") : QString("否"),
                            toolOnce ? QString("是") : QString("否"),
                            textOk ? QString("是") : QString("否"),
                            terminalOk ? QString("是") : QString("否"),
                            toolEventsOk ? QString("是") : QString("否"),
                            roundsOk ? QString("是") : QString("否"),
                            resultOk ? QString("是") : QString("否")));
        return 1;
    }

    logInfo(QString("离线自检通过：两轮对话、工具执行 1 次、最终文本 %1 字符、toolRounds=%2")
                .arg(finalText.size())
                .arg(finalToolRounds));
    return 0;
}

/**
 * @brief 在线联调：读配置 + 环境变量密钥，走真实 HTTP；无密钥时提示并退出 0。
 * @param[in] configPath 配置文件路径（`--live` 后的参数）
 * @return 进程退出码（无密钥/未提供路径 = 0；配置错误/网络失败/超时 = 1）
 */
int runLive(const QString &configPath)
{
    logInfo(QString("在线联调模式：使用真实网络（需要环境变量 DEEPSEEK_API_KEY）"));

    if (true == configPath.isEmpty())
    {
        logInfo(QString("未提供配置文件：用法 axon_example_harness --live <config.json>"
                        "（可先复制 lib/Example/config.example.json）"));
        return 0;
    }

    axon::Config config;  ///< 从文件解析出的配置（example 侧 I/O）
    QString message;      ///< 装载失败原因
    if (false == loadExampleConfig(configPath, &config, &message))
    {
        logWarning(QString("读取配置失败：%1").arg(message));
        return 1;
    }
    applyEnvironmentOverrides(&config);

    // 没有密钥：不算失败（离线可跑），只提示怎么配置
    if (true == config.provider.apiKey().isEmpty())
    {
        logInfo(QString("未检测到环境变量 %1 提供的 API Key，跳过在线联调（退出码 0，不算失败）")
                    .arg(config.provider.apiKeyEnv));
        return 0;
    }

    axon::Error error;  ///< 创建 Client 失败原因
    QScopedPointer<axon::Client> client(axon::Client::create(config, nullptr, &error));
    if (true == client.isNull())
    {
        logWarning(QString("创建 Client 失败：%1").arg(describeError(error)));
        return 1;
    }

    axon::Session *pSession = client->createSession(nullptr);  ///< 会话（随 Client 释放）
    if (nullptr == pSession)
    {
        logWarning(QString("创建会话失败（线程误用或 Client 正在析构）"));
        return 1;
    }

    // 运行期状态：全部由信号槽在同线程更新
    bool timedOut = false;   ///< 兜底超时是否命中
    bool failed = false;     ///< 是否收到 failed 终态
    bool finished = false;   ///< 是否收到 finished 终态
    QString content;         ///< 已收到的正文

    axon::Request *pRequest = pSession->send(QString("用一句话介绍 Axon"));  ///< 在线请求
    if (nullptr == pRequest)
    {
        logWarning(QString("发起请求失败（参数非法或线程误用）"));
        return 1;
    }

    QObject::connect(pRequest, &axon::Request::started, client.data(), [&]()
    {
        logInfo(QString("事件 started：请求已受理"));
    });
    QObject::connect(pRequest, &axon::Request::delta, client.data(), [&](const QString &text)
    {
        content.append(text);
        logInfo(QString("事件 delta：%1").arg(text));
    });
    QObject::connect(pRequest, &axon::Request::finished, client.data(),
                     [&](const axon::Response &response)
    {
        finished = true;
        content = response.message.content;
        logInfo(QString("事件 finished：finishReason=%1 正文=%2")
                    .arg(finishReasonName(response.finishReason), response.message.content));
        QCoreApplication::quit();
    });
    QObject::connect(pRequest, &axon::Request::failed, client.data(),
                     [&](const axon::Error &requestError)
    {
        failed = true;
        logWarning(QString("事件 failed：%1").arg(describeError(requestError)));
        QCoreApplication::quit();
    });
    QObject::connect(pRequest, &axon::Request::cancelled, client.data(), [&]()
    {
        failed = true;
        logWarning(QString("事件 cancelled：在线请求被取消"));
        QCoreApplication::quit();
    });

    // 兜底：网络挂起时不让示例永久等待
    QTimer::singleShot(kLiveTimeoutMs, QCoreApplication::instance(), [&]()
    {
        timedOut = true;
        logWarning(QString("在线联调超时（%1 ms）：强制退出").arg(kLiveTimeoutMs));
        QCoreApplication::quit();
    });

    QCoreApplication::exec();

    if (true == timedOut)
    {
        return 1;
    }
    if (true == failed)
    {
        return 1;
    }
    if (false == finished)
    {
        logWarning(QString("在线联调未收到 finished 终态"));
        return 1;
    }

    logInfo(QString("在线联调完成：正文 %1 字符").arg(content.size()));
    return 0;
}

} // namespace

/**
 * @brief 程序入口：解析 `--live` 与配置文件路径，分派到离线/在线流程。
 * @return 0 成功（含"无密钥跳过在线"）；1 失败
 */
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    const QStringList arguments = QCoreApplication::arguments();  ///< 命令行参数（含程序名）

    bool live = false;     ///< 是否在线联调
    QString configPath;    ///< 配置文件路径（非 -- 参数中最后一个生效）
    for (int index = 1; index < arguments.size(); ++index)
    {
        const QString argument = arguments.at(index);  ///< 当前参数
        if (QString("--live") == argument)
        {
            live = true;
            continue;
        }
        if (false == argument.startsWith(QString("--")))
        {
            configPath = argument;
        }
    }

    if (true == live)
    {
        return runLive(configPath);
    }
    return runOffline();
}
