/**
 * @file   tst_async.cpp
 * @brief  异步事件、线程与队列投递契约测试（阶段 3；A-01/A-06/A-10/A-12/A-13/A-14/A-17）。
 *
 * 设计依据：04 分册 §8.3 测试矩阵、§8.4 防 flaky 规则、§2.5（发射顺序与线程语义）、
 * §3.4（跨线程投递）与主文档 §10.2。
 *
 * 约定：
 * - 完全不联网、不碰文件/进程：假 provider 直接投递事件，工具用 `fake/FakeTool`；
 * - 不 `sleep`：等待一律用 `QTRY_*`；A-13 的"执行耗时"用有界自旋模拟（FakeTool 不记录区间，
 *   串行语义需要区间证据，故该用例带一个本地计时工具）；
 * - 跨线程用例的线程统一在 `cleanup()` 里 `quit()` + `wait(5000)`（04 §8.4 第 5 条）。
 *
 * **A 编号覆盖表（04 分册 §8.3；"本文件用例"列必须是本文件里真实存在的函数）**
 *
 * | A | 本文件用例 | 覆盖要点 / 去处 |
 * | --- | --- | --- |
 * | A-01 | `a01_streamEvents_deliveredInQueueOrder` | 队列 FIFO、`started` 先于 `finished`、不丢字 |
 * | A-02 | —（`tst_request_state.cpp::a02_duplicateTerminal_emitsFinishedOnce`） | 重复终态不在本文件 |
 * | A-03 | —（`tst_request_state.cpp::a03_cancelTwice_emitsCancelledOnce`） | 取消路径不在本文件 |
 * | A-04 | —（`tst_request_state.cpp::a04_providerIgnoresCancel_fallbackEmitsCancelled`） | 取消兜底不在本文件 |
 * | A-05 | —（`tst_request_state.cpp::a05_totalTimeout_failsWithTimeoutDetailTotal`） | 总时长超时不在本文件 |
 * | A-06 | `a06_nonStreaming_noPublicDelta` | 非流式：`started` 恰 1 次且早于 `finished`；公开 `delta` 0 次；正文完整 |
 * | A-07 | —（`tst_request_state.cpp::a07_terminal_autoDeletesLater`） | 自动释放不在本文件 |
 * | A-08 | —（`tst_request_state.cpp::a08_cancelInsideDeltaSlot_emitsCancelledOnce`） | 槽内取消不在本文件 |
 * | A-09 | —（`tst_request_state.cpp::a09_deleteLaterInsideFinishedSlot_keepsLifecycleSafe`） | 槽内释放不在本文件 |
 * | A-10 | `a10_crossThreadReceiver_receivesValueTypes` | `finished(Response)`/`failed(Error)` 跨线程按值送达；approval 信号部分见 `tst_approval.cpp`（tools 线） |
 * | A-11 | —（`tst_request_state.cpp::a11_toolEvents_emittedOnClientThread`） | 工具事件线程；approval 信号部分见 `tst_approval.cpp`（tools 线） |
 * | A-12 | `a12_cancelRunningTool_toolFinishedWithToolCancelled` | 取消后工具返回 `ToolCancelled`、`toolCallFinished` 仍发出 |
 * | A-13 | `a13_serialLimit_twoToolsDoNotOverlap` | `maxParallelCalls=1`：执行区间不重叠 |
 * | A-14 | `a14_crossThreadCall_rejectedInRelease` | 后半（仅 Release）；前半无事件循环 create 失败见 `tst_request_state.cpp` |
 * | A-15 | —（不是 tst_ 用例） | 公开头卫生由 `AxonHeaderHygiene` 目标 + `CheckPublicHeaders.cmake` 守卫覆盖（主文档 §10.3） |
 * | A-16 | —（`tst_approval.cpp`，tools 线） | `ToolApprovalReply` 生命周期归确认链路用例 |
 * | A-17 | `a17_started_queuedAfterSendReturns` | `send()` 之后才 connect 仍收到 `started`，且 `send()` 栈内无公开信号 |
 *
 * 本文件**无延后项**：不在本文件的 A 项都指向已存在的用例文件（`tst_request_state.cpp`/
 * `tst_approval.cpp`）或 CMake 守卫，没有"阶段 3 先跳过、以后补"的用例。
 *
 * 依赖（跨文件，不重叠写）：`fake/FakeTool.h` 由 tools 线维护、命名空间已迁到 `axon::testing`；
 * 本文件只按 `axon::testing::FakeTool` 引用，不改该假件（若 tools 线再改命名空间，以对方为准）。
 *
 * 本文件**未编译验证**（阶段 3 仓库无 C++ 编译器与 Qt 套件，见 AGENTS.md §3.1）。
 */
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#include <QtCore/QAtomicInt>
#include <QtCore/QDebug>
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonObject>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QPair>
#include <QtCore/QScopedPointer>
#include <QtCore/QSharedPointer>
#include <QtCore/QStringList>
#include <QtCore/QThread>

#include <Axon/Client.h>
#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/Request.h>
#include <Axon/Session.h>
#include <Axon/Tool.h>
#include <Axon/Types.h>

#include "fake/FakeLlmProvider.h"
#include "fake/FakeTool.h"

namespace {

/// 假 provider 的短别名
typedef axon::testing::FakeLlmProvider FakeProvider;

/// 脚本事件的短别名
typedef FakeProvider::Event FakeEvent;

/// 假工具的短别名（记录调用次数/线程、可按取消退出；假件归 tools 线，命名空间 axon::testing）
typedef axon::testing::FakeTool FakeTool;

/**
 * @brief 构造测试配置：DeepSeek 预设，并关闭"整轮总时长"。
 * @return 配置值对象
 */
axon::Config makeConfig()
{
    axon::Config config = axon::Config::deepSeekDefaults();
    config.provider.requestTimeoutMs = 0;
    // 核心域在首次请求前会拦截空密钥（R-3）：即使注入假 provider，也要给一个占位密钥
    config.provider.setApiKey(QString("sk-test-placeholder"));
    return config;
}

/**
 * @brief 无参工具的合法参数 Schema。
 * @return `{"type":"object","properties":{}}`（Tool.h 要求：不得返回空对象）
 */
QJsonObject emptyObjectSchema()
{
    QJsonObject schema;
    schema.insert(QString("type"), QString("object"));
    schema.insert(QString("properties"), QJsonObject());
    return schema;
}

/**
 * @brief 测试夹具：一个 FakeLlmProvider + Client + Session。
 *
 * 成员顺序保证 provider 先构造、后析构：Client 析构时 provider 仍存活（01 §3.2）。
 */
class TestRig
{
public:
    /**
     * @brief 按给定配置创建 Client 与会话。
     * @param config 配置值对象
     */
    explicit TestRig(const axon::Config &config)
    {
        m_client.reset(axon::Client::createWithProvider(config, &m_provider, nullptr, &m_error));
        if (false == m_client.isNull()) {
            m_session = m_client->createSession();
        }
    }

    /// @return 假 provider 引用
    FakeProvider &provider() { return m_provider; }

    /// @return 客户端指针；create 失败时为 nullptr
    axon::Client *client() const { return m_client.data(); }

    /// @return 会话指针；Client 创建成功时非空
    axon::Session *session() const { return m_session; }

    /// @return create 的失败原因
    const axon::Error &error() const { return m_error; }

private:
    FakeProvider m_provider;               ///< 假 provider（先构造、后析构）
    QScopedPointer<axon::Client> m_client; ///< 客户端唯一所有权
    axon::Session *m_session = nullptr;    ///< 会话（归 Client 所有，裸指针借用）
    axon::Error m_error;                   ///< create 失败原因
};

/**
 * @brief 跨线程用例的观测点：接收者线程写、测试线程读。
 *
 * 同步约定：先写普通字段，再对计数器做 release 自增；测试线程用 acquire 读计数器
 * 之后再读普通字段，保证看到完整的发布结果。
 */
struct CrossThreadProbe
{
    QAtomicInt finishedCount;   ///< finished(Response) 到达次数
    QAtomicInt failedCount;     ///< failed(Error) 到达次数
    QAtomicInt onWorkerThread;  ///< 最近一次回调是否在 worker 线程（1/0）
    QAtomicInt errorCode;       ///< failed 的错误码（int 形态）
    QString content;            ///< finished 的正文（由 finishedCount 发布）

    /// 构造：计数器归零
    CrossThreadProbe()
        : finishedCount(0)
        , failedCount(0)
        , onWorkerThread(0)
        , errorCode(0)
    {
    }
};

/**
 * @brief 记录每次执行区间的最小探针（A-13 串行语义的区间证据）。
 *
 * 为什么不用 `FakeTool`：它记录调用次数与线程，但不记录执行区间；"两个工具的执行区间
 * 不重叠"必须由工具侧打点才能证明。`execute()` 在工具线程运行，探针内部用互斥量保护。
 */
class IntervalProbe
{
public:
    /// 构造：开始计时
    IntervalProbe()
    {
        m_timer.start();
    }

    /**
     * @brief 记录一个执行区间。
     * @param start 开始时刻（相对探针创建时刻，毫秒）
     * @param end   结束时刻（相对探针创建时刻，毫秒）
     */
    void add(qint64 start, qint64 end)
    {
        QMutexLocker locker(&m_mutex);
        m_intervals.append(qMakePair(start, end));
    }

    /// @return 区间快照（按记录顺序）
    QList<QPair<qint64, qint64> > intervals() const
    {
        QMutexLocker locker(&m_mutex);
        return m_intervals;
    }

    /// @return 当前相对时刻（毫秒）
    qint64 elapsed() const
    {
        return m_timer.elapsed();
    }

private:
    QElapsedTimer m_timer;                     ///< 时基
    mutable QMutex m_mutex;                    ///< 保护区间列表
    QList<QPair<qint64, qint64> > m_intervals; ///< 执行区间
};

/// 记录执行区间的计时工具（A-13：两个实例验证 maxParallelCalls=1 的串行语义）
class TimedTool : public axon::Tool
{
public:
    /**
     * @brief 构造。
     * @param toolName 工具名
     * @param probe    区间探针（生命周期长于工具）
     * @param spinMs   自旋模拟的执行耗时（毫秒）
     */
    TimedTool(const QString &toolName, IntervalProbe *probe, int spinMs)
        : m_name(toolName)
        , m_pProbe(probe)
        , m_spinMs(spinMs)
    {
    }

    /// 工具名
    QString name() const override { return m_name; }

    /// 给模型看的一句话说明
    QString description() const override { return QString("记录执行区间的测试工具"); }

    /// 参数 Schema（无参工具也必须给出 type/properties）
    QJsonObject parametersSchema() const override
    {
        return emptyObjectSchema();
    }

    /**
     * @brief 执行：有界自旋后记录 [start, end) 区间。
     * @return true 成功
     */
    bool execute(const QJsonObject &, axon::ToolContext &, axon::ToolResult *result,
                 axon::Error *) override
    {
        const qint64 start = m_pProbe->elapsed();
        QElapsedTimer spinTimer;
        spinTimer.start();
        while (spinTimer.elapsed() < m_spinMs) {
            QThread::yieldCurrentThread();
        }
        m_pProbe->add(start, m_pProbe->elapsed());
        result->text = QString("timed-ok");
        return true;
    }

private:
    QString m_name;          ///< 工具名
    IntervalProbe *m_pProbe; ///< 区间探针（不拥有）
    int m_spinMs;            ///< 模拟耗时（毫秒）
};

} // namespace

/**
 * @brief 异步事件、线程与队列投递契约测试。
 */
class TestAsync : public QObject
{
    Q_OBJECT

private slots:
    /// A-17：`send()` 返回后才 connect 也能收到 started（R-6 队列投递）
    void a17_started_queuedAfterSendReturns();

    /// A-01：队列投递顺序（started → delta → finished，FIFO、不丢字）
    void a01_streamEvents_deliveredInQueueOrder();

    /// A-06：非流式不发公开 delta，正文完整落在 Response
    void a06_nonStreaming_noPublicDelta();

    /// A-10：finished(Response)/failed(Error) 在别的线程的接收者处按值送达
    void a10_crossThreadReceiver_receivesValueTypes();

    /// A-12：取消整轮时在途工具返回 ToolCancelled，toolCallFinished 仍发出
    void a12_cancelRunningTool_toolFinishedWithToolCancelled();

    /// A-13：maxParallelCalls=1 时同一轮多个工具串行执行（区间不重叠）
    void a13_serialLimit_twoToolsDoNotOverlap();

    /// A-14（后半）：跨线程调用 Client API 被拒绝（Release 返回 false/空）
    void a14_crossThreadCall_rejectedInRelease();

    /// 每个用例结束后停线程、销毁接收者（04 §8.4 第 5 条）
    void cleanup();

private:
    QThread *m_pWorkerThread = nullptr; ///< 跨线程用例的工作线程
    QObject *m_pReceiver = nullptr;     ///< 工作线程里的接收者
};

void TestAsync::a17_started_queuedAfterSendReturns()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("甲"))
        << FakeEvent::finished());

    axon::Request *request = rig.session()->send(QString("队列投递"));
    QVERIFY(nullptr != request);

    // 关键：spy 在 send() 返回之后才创建；started 必须仍在事件队列里（A-17/R-6）
    QSignalSpy startedSpy(request, &axon::Request::started);
    QSignalSpy finishedSpy(request, &axon::Request::finished);

    QTRY_COMPARE_WITH_TIMEOUT(startedSpy.count(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
}

void TestAsync::a01_streamEvents_deliveredInQueueOrder()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("一"))
        << FakeEvent::contentDelta(QString("二"))
        << FakeEvent::contentDelta(QString("三"))
        << FakeEvent::finished());

    axon::Request *request = rig.session()->send(QString("顺序"));
    QVERIFY(nullptr != request);

    QStringList order;
    QString deltaText;
    QObject::connect(request, &axon::Request::started, this, [&order]() {
        order.append(QString("started"));
    });
    QObject::connect(request, &axon::Request::delta, this, [&order, &deltaText](const QString &text) {
        order.append(QString("delta"));
        deltaText.append(text);
    });
    QObject::connect(request, &axon::Request::finished, this, [&order](const axon::Response &) {
        order.append(QString("finished"));
    });
    QSignalSpy finishedSpy(request, &axon::Request::finished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    QVERIFY2(2 <= order.size(), "至少应有 started 与 finished 两个事件");
    QCOMPARE(order.first(), QString("started"));
    QCOMPARE(order.last(), QString("finished"));
    QCOMPARE(deltaText, QString("一二三"));                 // 队列 FIFO、不丢字、不重发
    const axon::Response response = finishedSpy.at(0).at(0).value<axon::Response>();
    QCOMPARE(response.message.content, deltaText);
}

void TestAsync::a06_nonStreaming_noPublicDelta()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    // 非流式：适配器内部合成一次增量，核心域只累加进 Response，不发公开 delta（04 §4.6）
    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("全文一次给"))
        << FakeEvent::finished());

    axon::RequestOptions options;
    options.stream = false;
    axon::Request *request = rig.session()->send(QString("非流式"), options);
    QVERIFY(nullptr != request);

    QSignalSpy startedSpy(request, &axon::Request::started);
    QSignalSpy deltaSpy(request, &axon::Request::delta);
    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QStringList order;
    QObject::connect(request, &axon::Request::started, this, [&order]() {
        order.append(QString("started"));
    });
    QObject::connect(request, &axon::Request::finished, this, [&order](const axon::Response &) {
        order.append(QString("finished"));
    });

    QTRY_COMPARE_WITH_TIMEOUT(startedSpy.count(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
    QCOMPARE(startedSpy.count(), 1);                        // A-06：started 恰 1 次
    QCOMPARE(deltaSpy.count(), 0);                          // A-06：公开 delta 次数为 0
    QCOMPARE(order.indexOf(QString("started")), 0);         // A-06：started 先于 finished
    QVERIFY2(order.indexOf(QString("finished")) > order.indexOf(QString("started")),
             "非流式也必须先发 started 再发 finished（04 §8.3 A-06）");
    const axon::Response response = finishedSpy.at(0).at(0).value<axon::Response>();
    QCOMPARE(response.message.content, QString("全文一次给"));
    QCOMPARE(rig.provider().sentRequests().at(0).stream, false);  // stream 标记已下发
}

void TestAsync::a10_crossThreadReceiver_receivesValueTypes()
{
    // 工作线程：QThread 默认 run() = exec()，自带事件循环（04 §8.4）
    m_pWorkerThread = new QThread();
    m_pWorkerThread->setObjectName(QString("axon-test-worker"));
    m_pWorkerThread->start();
    m_pReceiver = new QObject();
    m_pReceiver->moveToThread(m_pWorkerThread);
    QThread *pWorker = m_pWorkerThread;

    // 第一阶段：finished(Response) 跨线程按值送达
    {
        TestRig rig(makeConfig());
        QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
        rig.provider().setScript(QList<FakeEvent>()
            << FakeEvent::streamStarted()
            << FakeEvent::contentDelta(QString("跨线程正文"))
            << FakeEvent::finished());

        axon::Request *request = rig.session()->send(QString("跨线程"));
        QVERIFY(nullptr != request);

        QSharedPointer<CrossThreadProbe> probe(new CrossThreadProbe());
        QObject::connect(request, &axon::Request::finished, m_pReceiver,
                         [probe, pWorker](const axon::Response &response) {
                             probe->content = response.message.content;
                             probe->onWorkerThread.storeRelease(
                                 QThread::currentThread() == pWorker ? 1 : 0);
                             probe->finishedCount.fetchAndAddRelease(1);
                         }, Qt::QueuedConnection);

        QTRY_COMPARE_WITH_TIMEOUT(probe->finishedCount.loadAcquire(), 1, 5000);
        QCOMPARE(probe->onWorkerThread.loadAcquire(), 1);
        QCOMPARE(probe->content, QString("跨线程正文"));    // Response 元类型已注册
    }

    // 第二阶段：failed(Error) 跨线程按值送达
    {
        TestRig rig(makeConfig());
        QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
        axon::Error remoteError;
        remoteError.code = axon::ErrorCode::RateLimited;
        remoteError.message = QString("触发限流");
        remoteError.httpStatus = 429;
        remoteError.retryAfterMs = 1000;
        remoteError.retryable = true;
        rig.provider().setScript(QList<FakeEvent>()
            << FakeEvent::streamStarted()
            << FakeEvent::error(remoteError));

        axon::Request *request = rig.session()->send(QString("跨线程错误"));
        QVERIFY(nullptr != request);

        QSharedPointer<CrossThreadProbe> probe(new CrossThreadProbe());
        QObject::connect(request, &axon::Request::failed, m_pReceiver,
                         [probe, pWorker](const axon::Error &error) {
                             probe->errorCode.storeRelease(static_cast<int>(error.code));
                             probe->onWorkerThread.storeRelease(
                                 QThread::currentThread() == pWorker ? 1 : 0);
                             probe->failedCount.fetchAndAddRelease(1);
                         }, Qt::QueuedConnection);

        QTRY_COMPARE_WITH_TIMEOUT(probe->failedCount.loadAcquire(), 1, 5000);
        QCOMPARE(probe->onWorkerThread.loadAcquire(), 1);
        QCOMPARE(probe->errorCode.loadAcquire(),
                 static_cast<int>(axon::ErrorCode::RateLimited));
    }
}

void TestAsync::a12_cancelRunningTool_toolFinishedWithToolCancelled()
{
    FakeTool tool(QString("cancel_aware"));              // 工具先于 Client 构造 → 后于 Client 析构
    tool.setParametersSchema(emptyObjectSchema());
    tool.setMode(FakeTool::Mode::BlockUntilCancelled);
    tool.setBlockTimeoutMs(3000);                        // 兜底：取消标志未生效时按成功返回

    axon::Config config = makeConfig();
    // 该轮 provider 已发过终态（tool_calls 收尾），取消时 provider 不会再回 onCancelled；
    // 把兜底压到 1000 ms，让"取消终态"在用例时限内确定发生（R-12）。
    config.provider.cancelFallbackMs = 1000;
    TestRig rig(config);
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    axon::Error registerError;
    QVERIFY2(true == rig.client()->registerTool(&tool, &registerError),
             qPrintable(registerError.message));
    QVERIFY2(true == rig.client()->setToolEnabled(tool.name(), true), "注册后还需显式启用");

    axon::ToolCall call;
    call.id = QString("call_cancel");
    call.name = tool.name();
    call.argumentsJson = QString("{}");

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::toolCalls(QList<axon::ToolCall>() << call)
        << FakeEvent::finished(axon::FinishReason::ToolCalls));

    axon::Request *request = rig.session()->send(QString("取消工具"));
    QVERIFY(nullptr != request);

    QSignalSpy toolStartedSpy(request, &axon::Request::toolCallStarted);
    QSignalSpy toolFinishedSpy(request, &axon::Request::toolCallFinished);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(toolStartedSpy.count(), 1, 5000);

    // 工具已提交到工具线程后取消整轮：置协作式取消标志（03 §7.4）
    request->cancel();

    QTRY_COMPARE_WITH_TIMEOUT(toolFinishedSpy.count(), 1, 5000);
    const axon::Error toolError = toolFinishedSpy.at(0).at(2).value<axon::Error>();
    QCOMPARE(toolError.code, axon::ErrorCode::ToolCancelled);   // A-12：取消也算完成
    QVERIFY2(true == tool.cancellationObserved(), "工具应观察到协作式取消标志");
    QCOMPARE(tool.callCount(), 1);
    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);   // 整轮终态仍是 cancelled
}

void TestAsync::a13_serialLimit_twoToolsDoNotOverlap()
{
    IntervalProbe probe;
    TimedTool toolA(QString("timed_a"), &probe, 3);      // 先于 Client 构造
    TimedTool toolB(QString("timed_b"), &probe, 3);
    TestRig rig(makeConfig());                           // maxParallelCalls 默认 1（串行）
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    axon::Error registerError;
    QVERIFY2(true == rig.client()->registerTool(&toolA, &registerError),
             qPrintable(registerError.message));
    QVERIFY2(true == rig.client()->registerTool(&toolB, &registerError),
             qPrintable(registerError.message));
    QVERIFY2(true == rig.client()->setToolEnabled(toolA.name(), true), "启用 timed_a");
    QVERIFY2(true == rig.client()->setToolEnabled(toolB.name(), true), "启用 timed_b");

    axon::ToolCall callA;
    callA.id = QString("call_a");
    callA.name = toolA.name();
    callA.argumentsJson = QString("{}");
    axon::ToolCall callB;
    callB.id = QString("call_b");
    callB.name = toolB.name();
    callB.argumentsJson = QString("{}");

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::toolCalls(QList<axon::ToolCall>() << callA << callB)
        << FakeEvent::finished(axon::FinishReason::ToolCalls));

    axon::Request *request = rig.session()->send(QString("串行工具"));
    QVERIFY(nullptr != request);

    QSignalSpy toolFinishedSpy(request, &axon::Request::toolCallFinished);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(toolFinishedSpy.count(), 2, 5000);

    const QList<QPair<qint64, qint64> > intervals = probe.intervals();
    QCOMPARE(intervals.size(), 2);
    // 串行：按记录顺序，前一次结束不晚于后一次开始（区间不重叠，A-13）
    QVERIFY2(intervals.at(0).second <= intervals.at(1).first,
             "maxParallelCalls=1 时两个工具的执行区间不得重叠（A-13）");

    // 等第二轮请求真正发出后再取消（此时 provider 的当前请求是第二轮，取消可确定回报）
    QTRY_COMPARE_WITH_TIMEOUT(rig.provider().sendChatCount(), 2, 5000);
    request->cancel();
    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);
}

void TestAsync::a14_crossThreadCall_rejectedInRelease()
{
#ifdef QT_NO_DEBUG
    FakeTool tool(QString("thread_probe"));              // 先于 Client 构造 → 晚于 Client 析构
    tool.setParametersSchema(emptyObjectSchema());

    // 未注册的第二个工具：专用于跨线程 registerTool 误用（03 §8.3 T-32 要求三个方法都验）
    FakeTool pendingTool(QString("thread_probe_pending"));
    pendingTool.setParametersSchema(emptyObjectSchema());

    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    axon::Error registerError;
    QVERIFY2(true == rig.client()->registerTool(&tool, &registerError),
             qPrintable(registerError.message));

    /**
     * @brief 在没有事件循环的线程里调用 Client 公开方法（Release：应被拒绝而非崩溃）。
     */
    class MisuseThread : public QThread
    {
    public:
        /**
         * @brief 构造。
         * @param client    被误用的 Client（不拥有）
         * @param toolName  已注册的工具名（线程误用是唯一失败原因）
         * @param pTool     待跨线程注册的工具（未注册；线程误用是唯一失败原因）
         */
        MisuseThread(axon::Client *client, const QString &toolName, axon::Tool *pTool)
            : m_pClient(client)
            , m_toolName(toolName)
            , m_pTool(pTool)
        {
        }

        bool registerResult = true;     ///< registerTool 的返回值
        axon::Error registerError;      ///< registerTool 的失败原因
        bool setEnabledResult = true;   ///< setToolEnabled 的返回值
        int availableCount = -1;        ///< availableTools 的返回条数

    protected:
        /// 线程体：跨线程调用公开 API
        void run() override
        {
            registerResult = m_pClient->registerTool(m_pTool, &registerError);
            setEnabledResult = m_pClient->setToolEnabled(m_toolName, true);
            availableCount = m_pClient->availableTools().size();
        }

    private:
        axon::Client *m_pClient;        ///< 被误用的客户端（不拥有）
        QString m_toolName;             ///< 已注册的工具名
        axon::Tool *m_pTool;            ///< 待跨线程注册的工具（不拥有）
    };

    MisuseThread thread(rig.client(), tool.name(), &pendingTool);
    thread.start();
    QVERIFY2(true == thread.wait(5000), "误用线程未在 5 s 内退出");
    QVERIFY2(false == thread.registerResult,
             "跨线程 registerTool 应被拒绝并返回 false（R-7；工具未注册，故 false 只能来自线程校验）");
    QCOMPARE(thread.registerError.code, axon::ErrorCode::ConfigInvalid);  // 04 §3.8：线程误用统一 ConfigInvalid
    QVERIFY2(false == thread.setEnabledResult,
             "跨线程调用应被拒绝并返回 false（R-7；工具已注册，故 false 只能来自线程校验）");
    QCOMPARE(thread.availableCount, 0);                  // 查询类返回空列表
#else
    QSKIP("Debug 构建下跨线程调用（registerTool/setToolEnabled）会触发 Q_ASSERT（A-14 约定），本用例只在 Release 构建验证");
#endif
}

void TestAsync::cleanup()
{
    if (nullptr != m_pWorkerThread) {
        m_pWorkerThread->quit();
        if (false == m_pWorkerThread->wait(5000)) {
            qWarning("[tests] 工作线程未在 5 s 内退出");
        }
    }
    delete m_pReceiver;                                  // 线程已停，跨线程析构安全
    m_pReceiver = nullptr;
    delete m_pWorkerThread;
    m_pWorkerThread = nullptr;
}

QTEST_GUILESS_MAIN(TestAsync)
#include "tst_async.moc"
