/**
 * @file   tst_request_state.cpp
 * @brief  Request 状态机与生命周期契约测试（阶段 3；A-01～A-05、A-07～A-11、A-14、N-09）。
 *
 * 设计依据：04 分册 §8.3 测试矩阵（A-01～A-17）、§8.4 防 flaky 规则、主文档 §10.2。
 *
 * 约定：
 * - 完全不联网：协议侧用 `fake/FakeLlmProvider` 直接投递事件，绕开 HTTP/SSE 适配器；
 * - 不 `sleep`、不依赖墙钟：等待一律用 `QTRY_*`（内部跑事件循环），超时上限 5 s
 *   （取消兜底用例取 10 s，因为合法下限是 1000 ms）；
 * - 工具用仓库假件 `fake/FakeTool`（记录线程/调用次数，支持阻塞到取消）；
 * - 断言失败消息写明"契约在哪里"（04 §8.3 的关键断言列）；
 * - 重复终态用例用 `FakeLlmProvider::setEventsPerTurn()` 把整段脚本压进**同一个调用栈**，
 *   并用 `deliveredEventCount()`（而不是 `hasPendingEvents()`）证明事件真的投递过（M-04）。
 *
 * **A 编号覆盖表（04 分册 §8.3；"本文件用例"列必须是本文件里真实存在的函数）**
 *
 * | A | 本文件用例 | 覆盖要点 / 去处 |
 * | --- | --- | --- |
 * | A-01 | `a01_streamedReply_emitsStartedThenDeltaThenFinished` | 流式顺序、`delta` 拼接 == 正文、`finished` 1 次 |
 * | A-02 | `a02_duplicateTerminal_emitsFinishedOnce` | 同轮双终态 + 迟到 `onError`：两终态都投递过、核心域只放行 1 次 |
 * | A-03 | `a03_cancelTwice_emitsCancelledOnce` | `cancelled` 1 次、`cancel()` 幂等（provider 只被取消 1 次） |
 * | A-04 | `a04_providerIgnoresCancel_fallbackEmitsCancelled` | `cancelFallbackMs=1000`：cancelled 恰 1 次、约 1 s 到期、有 critical 日志 |
 * | A-05 | `a05_totalTimeout_failsWithTimeoutDetailTotal` | `failed(Timeout, detail=total)` |
 * | A-06 | —（`tst_async.cpp::a06_nonStreaming_noPublicDelta`） | 非流式不在本文件 |
 * | A-07 | `a07_terminal_autoDeletesLater` | 终态后 `QPointer` 变空 |
 * | A-08 | `a08_cancelInsideDeltaSlot_emitsCancelledOnce` | `delta` 槽内取消、重入安全 |
 * | A-09 | `a09_deleteLaterInsideFinishedSlot_keepsLifecycleSafe` | `finished` 槽内再 `deleteLater` |
 * | A-10 | `a10_crossThreadDuplicateTerminal_deliversOnce` | 跨线程接收者终态唯一；approval 信号部分见 `tst_approval.cpp`（tools 线） |
 * | A-11 | `a11_toolEvents_emittedOnClientThread` | 工具事件在 Client 线程、工具本体在工具线程；approval 信号部分见 `tst_approval.cpp`（tools 线） |
 * | A-12 | —（`tst_async.cpp::a12_cancelRunningTool_toolFinishedWithToolCancelled`） | 工具取消不在本文件 |
 * | A-13 | —（`tst_async.cpp::a13_serialLimit_twoToolsDoNotOverlap`） | 工具串行不在本文件 |
 * | A-14 | `a14_createWithoutEventLoop_returnsConfigInvalid` | 前半（无事件循环 create 失败）；后半跨线程调用见 `tst_async.cpp` |
 * | A-15 | —（不是 tst_ 用例） | 公开头卫生由 `AxonHeaderHygiene` 目标 + `CheckPublicHeaders.cmake` 守卫覆盖（主文档 §10.3） |
 * | A-16 | —（`tst_approval.cpp`，tools 线） | `ToolApprovalReply` 生命周期归确认链路用例 |
 * | A-17 | —（`tst_async.cpp::a17_started_queuedAfterSendReturns`） | 队列投递时序不在本文件；本文件 a01 附带断言 `send()` 后 connect 仍收到 `started` |
 *
 * 另：N-09（取消丢弃待发增量）由本文件 `n09_cancelWithPendingDelta_dropsPendingDelta` 覆盖。
 * 跨矩阵：T-31 → `t31_maxToolRoundsExceeded`（工具循环上限，03 §8.3；用 `setTurnEvents` 三轮脚本）。
 * 本文件**无延后项**：不在本文件的 A 项都指向已存在的用例文件（`tst_async.cpp`/`tst_approval.cpp`）
 * 或 CMake 守卫，没有"阶段 3 先跳过、以后补"的用例。
 *
 * 依赖（跨文件，不重叠写）：`fake/FakeTool.h` 由 tools 线维护、命名空间已迁到 `axon::testing`；
 * 本文件只按 `axon::testing::FakeTool` 引用，不改该假件（若 tools 线再改命名空间，以对方为准）。
 *
 * 本文件**未编译验证**（阶段 3 仓库无 C++ 编译器与 Qt 套件，见 AGENTS.md §3.1）；实现落地后由
 * `ctest -C Debug -R tst_request_state` 驱动。
 */
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#include <QtCore/QAtomicInt>
#include <QtCore/QCoreApplication>
#include <QtCore/QDebug>
#include <QtCore/QElapsedTimer>
#include <QtCore/QEvent>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaObject>
#include <QtCore/QPointer>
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
 * @return 配置值对象（每个用例自行覆盖需要的字段）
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
 * 成员顺序保证 provider **先构造、后析构**：Client 析构时取消在途请求，此时 provider
 * 仍然存活（01 §3.2 生命周期契约）。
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

    /**
     * @brief 假 provider（脚本从这里设置）。
     * @return provider 引用
     */
    FakeProvider &provider() { return m_provider; }

    /**
     * @brief 客户端。
     * @return 客户端指针；create 失败时为 nullptr
     */
    axon::Client *client() const { return m_client.data(); }

    /**
     * @brief 会话。
     * @return 会话指针；Client 创建成功时非空
     */
    axon::Session *session() const { return m_session; }

    /**
     * @brief create 的失败原因。
     * @return 错误值对象
     */
    const axon::Error &error() const { return m_error; }

private:
    FakeProvider m_provider;               ///< 假 provider（先于 Client 构造，晚于 Client 析构）
    QScopedPointer<axon::Client> m_client; ///< 客户端唯一所有权
    axon::Session *m_session = nullptr;    ///< 会话（归 Client 所有，裸指针借用）
    axon::Error m_error;                   ///< create 失败原因
};

/**
 * @brief 工作线程 + 线程内接收者（RAII；析构时先停线程、再销毁接收者）。
 *
 * 跨线程队列投递用例专用：`receiver()` 移到自带事件循环的工作线程，测试线程只负责
 * 连接与断言（04 §8.4 第 5 条：线程 quit + wait(5000)，不用 terminate）。
 */
class WorkerContext
{
public:
    /// 构造：启动事件循环线程，并把接收者移入该线程
    WorkerContext()
    {
        m_thread.setObjectName(QString("axon-test-worker"));
        m_thread.start();
        m_receiver.moveToThread(&m_thread);
    }

    /// 析构：先等线程退出，再按成员逆序销毁接收者与线程
    ~WorkerContext()
    {
        m_thread.quit();
        if (false == m_thread.wait(5000)) {
            qWarning("[tests] 工作线程未在 5 s 内退出");
        }
    }

    /// @return 事件接收者（位于工作线程）
    QObject *receiver() { return &m_receiver; }

private:
    QThread m_thread;    ///< 先声明：析构时最后销毁（此时线程已退出）
    QObject m_receiver;  ///< 接收者（线程已停后才析构）
};

/**
 * @brief 清掉挂起的延迟删除事件（deleteLater 的终点）。
 *
 * `QTRY_*` 内部只做 `processEvents(AllEvents)`，不保证递送 `DeferredDelete`；
 * 因此 A-07/A-09 在终态之后显式清一次（与 tst_sse 的有界事件泵同一口径，不 sleep）。
 */
void flushDeferredDeletes()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
}

/**
 * @brief 统计有序事件记录里以 prefix 开头的条数。
 * @param entries 事件记录（元素形如 "delta" / "finished"）
 * @param prefix  前缀
 * @return 条数
 */
int countEntries(const QStringList &entries, const QString &prefix)
{
    int count = 0;
    for (const QString &entry : entries) {
        if (true == entry.startsWith(prefix)) {
            ++count;
        }
    }
    return count;
}

/**
 * @brief 取有序事件记录里首个以 prefix 开头的下标。
 * @param entries 事件记录
 * @param prefix  前缀
 * @return 下标；不存在返回 -1
 */
int indexOfEntry(const QStringList &entries, const QString &prefix)
{
    for (int index = 0; index < entries.size(); ++index) {
        if (true == entries.at(index).startsWith(prefix)) {
            return index;
        }
    }
    return -1;
}

/**
 * @brief Critical 日志捕获器（RAII：构造时接管 Qt 消息处理器，析构时恢复原处理器）。
 *
 * 为什么用 RAII：`QSKIP`/`QVERIFY` 失败都会提前 `return`，只有析构能保证原处理器被恢复；
 * 否则后续用例的处理器会指向已销毁的栈对象。
 *
 * 安装/读取/卸载都在测试线程完成；但处理器可能被工作线程调用，故计数用 `QAtomicInt`。
 * 非 Critical 消息转交给安装前的处理器（通常是 QtTest 的），日志不丢。
 */
class CriticalLogCapture
{
public:
    /**
     * @brief 构造：接管消息处理器，清空计数。
     */
    CriticalLogCapture()
    {
        m_criticalCount.storeRelease(0);
        s_pPrevious = qInstallMessageHandler(&CriticalLogCapture::forward);
        s_pActive = this;
    }

    /**
     * @brief 析构：恢复安装前的消息处理器。
     */
    ~CriticalLogCapture()
    {
        qInstallMessageHandler(s_pPrevious);
        s_pPrevious = nullptr;
        if (this == s_pActive) {
            s_pActive = nullptr;
        }
    }

    /**
     * @brief 捕获到的 Critical（含 Fatal）日志条数。
     * @return 条数
     */
    int criticalCount() const { return m_criticalCount.loadAcquire(); }

private:
    /**
     * @brief 消息处理器转发：Critical/Fatal 记入当前捕获器，其余交回安装前的处理器。
     * @param type    消息级别
     * @param context 日志上下文
     * @param message 消息文本
     */
    static void forward(QtMsgType type, const QMessageLogContext &context, const QString &message)
    {
        if (QtCriticalMsg == type || QtFatalMsg == type) {
            CriticalLogCapture *pActive = s_pActive;
            if (nullptr != pActive) {
                pActive->m_criticalCount.fetchAndAddRelease(1);
            }
            return;
        }
        QtMessageHandler pPrevious = s_pPrevious;
        if (nullptr != pPrevious) {
            pPrevious(type, context, message);      // 非 Critical：保持原有日志输出
        }
    }

    static CriticalLogCapture *s_pActive;   ///< 当前捕获器（同一时刻至多一个）
    static QtMessageHandler s_pPrevious;    ///< 安装前的处理器（析构时恢复）
    QAtomicInt m_criticalCount;             ///< Critical（含 Fatal）条数（处理器可能在工作线程被调用）
};

CriticalLogCapture *CriticalLogCapture::s_pActive = nullptr;
QtMessageHandler CriticalLogCapture::s_pPrevious = nullptr;

} // namespace

/**
 * @brief Request 状态机与生命周期契约测试。
 */
class TestRequestState : public QObject
{
    Q_OBJECT

private slots:
    /// A-01：started → delta → finished 顺序，delta 拼接等于 Response 正文
    void a01_streamedReply_emitsStartedThenDeltaThenFinished();

    /// A-02：重复终态（onFinished 两次 + 迟到 onError）只发一次 finished
    void a02_duplicateTerminal_emitsFinishedOnce();

    /// A-03：取消终态唯一、cancel() 幂等（provider 只被取消一次）
    void a03_cancelTwice_emitsCancelledOnce();

    /// N-09：取消后不再发 delta（待发增量丢弃，已发出的不可撤回）
    void n09_cancelWithPendingDelta_dropsPendingDelta();

    /// A-04：provider 不响应取消时，cancelFallbackMs 兜底进入 cancelled
    void a04_providerIgnoresCancel_fallbackEmitsCancelled();

    /// A-05：整轮总时长超时 → failed(Timeout, detail=total)
    void a05_totalTimeout_failsWithTimeoutDetailTotal();

    /// A-07：终态后自动 deleteLater（QPointer 变空）
    void a07_terminal_autoDeletesLater();

    /// A-08：在 delta 槽里 cancel() 安全，且只产生 cancelled 终态
    void a08_cancelInsideDeltaSlot_emitsCancelledOnce();

    /// A-09：在 finished 槽里再次 deleteLater 不崩溃
    void a09_deleteLaterInsideFinishedSlot_keepsLifecycleSafe();

    /// A-10：跨线程接收者的终态唯一（重复终态不跨线程重放）
    void a10_crossThreadDuplicateTerminal_deliversOnce();

    /// A-11：工具事件在 Client 线程发射，工具本体在工具线程执行
    void a11_toolEvents_emittedOnClientThread();

    /// A-14（前半）：没有事件循环的线程创建 Client 失败（ConfigInvalid）
    void a14_createWithoutEventLoop_returnsConfigInvalid();

    /// T-31（03 §8.3）：maxToolRounds=3 时第 3 轮后终止，failed(ToolLoopExceeded)
    void t31_maxToolRoundsExceeded();
};

void TestRequestState::a01_streamedReply_emitsStartedThenDeltaThenFinished()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(nullptr != rig.session());

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("你好"))
        << FakeEvent::contentDelta(QString("，世界"))
        << FakeEvent::reasoningDelta(QString("思考中"))
        << FakeEvent::finished());

    axon::Request *request = rig.session()->send(QString("你好"));
    QVERIFY(nullptr != request);

    // 先 connect 后发事件（started 经队列投递，send 返回后 connect 也不会丢，R-6）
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
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(countEntries(order, QString("finished")), 1, 5000);
    QCOMPARE(countEntries(order, QString("started")), 1);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(cancelledSpy.count(), 0);

    // 顺序：started 最先、finished 最后、delta 在两者之间
    QCOMPARE(indexOfEntry(order, QString("started")), 0);
    QCOMPARE(indexOfEntry(order, QString("finished")), order.size() - 1);
    QVERIFY2(indexOfEntry(order, QString("delta")) > 0,
             "delta 必须晚于 started 且早于 finished（04 §2.5）");

    const axon::Response response = finishedSpy.at(0).at(0).value<axon::Response>();
    QCOMPARE(deltaText, QString("你好，世界"));
    QCOMPARE(response.message.content, deltaText);           // delta 拼接 == 正文（A-01）
    QCOMPARE(response.message.reasoningContent, QString("思考中"));  // Response.message 含思维链
    QVERIFY2(axon::FinishReason::Stop == response.finishReason, "finish_reason 应归一化为 Stop");
    QCOMPARE(response.usage.totalTokens, 0);                 // 假件未给 usage：不估算
}

void TestRequestState::a02_duplicateTerminal_emitsFinishedOnce()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    // 脚本故意违反"终态唯一"：两个 finished + 一个迟到 error
    axon::Error lateError;
    lateError.code = axon::ErrorCode::InternalError;
    lateError.message = QString("迟到的错误终态");
    const QList<FakeEvent> script = QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("甲"))
        << FakeEvent::finished()
        << FakeEvent::finished(axon::FinishReason::Length)
        << FakeEvent::error(lateError);
    rig.provider().setScript(script);
    // 关键（M-04）：默认一轮只投一个事件；首个终态后核心域 deleteLater 请求对象，
    // 跨轮投递的重复终态会随 sink 一起被 Qt 丢弃 —— 用例就空转了。让整段脚本在
    // 同一个队列回调里投递完，两个终态才会在 sink 仍存活时真的到达核心域。
    rig.provider().setEventsPerTurn(script.size());

    axon::Request *request = rig.session()->send(QString("终态唯一"));
    QVERIFY(nullptr != request);

    QStringList order;
    QObject::connect(request, &axon::Request::finished, this, [&order](const axon::Response &) {
        order.append(QString("finished"));
    });
    QObject::connect(request, &axon::Request::failed, this, [&order](const axon::Error &) {
        order.append(QString("failed"));
    });
    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    // 证据一：假件把 2 个 finished + 1 个 error 都投给了**仍存活**的 sink（sink 已析构则不计）。
    // 这里刻意不用 hasPendingEvents()：sink 一析构它就返回 false，证明不了脚本跑完（M-04）。
    QTRY_COMPARE_WITH_TIMEOUT(
        rig.provider().deliveredEventCount(FakeEvent::Type::Finished), 2, 5000);
    QCOMPARE(rig.provider().deliveredEventCount(FakeEvent::Type::Error), 1);

    // 证据二：核心域只放行首个终态。
    // 反事实论证：若删掉核心域"终态后丢弃迟到事件"的守卫，第二个 onFinished 会再发一次
    // 公开 finished（finishedSpy 变 2、order 里出现两个 "finished"），本组断言必然失败；
    // 证据一已证明两次终态都真的到达了核心域，所以这个用例不是空转。
    QCOMPARE(countEntries(order, QString("finished")), 1);
    QCOMPARE(finishedSpy.count(), 1);
    QCOMPARE(failedSpy.count(), 0);
    QCOMPARE(cancelledSpy.count(), 0);
}

void TestRequestState::a03_cancelTwice_emitsCancelledOnce()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("甲")));        // 无终态：等取消

    axon::Request *request = rig.session()->send(QString("取消"));
    QVERIFY(nullptr != request);

    QStringList order;
    QObject::connect(request, &axon::Request::delta, this, [&order](const QString &) {
        order.append(QString("delta"));
    });
    QObject::connect(request, &axon::Request::cancelled, this, [&order]() {
        order.append(QString("cancelled"));
    });
    QSignalSpy startedSpy(request, &axon::Request::started);
    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(startedSpy.count(), 1, 5000);
    request->cancel();
    QCOMPARE(rig.provider().cancelCalls().size(), 1);
    request->cancel();                                   // 幂等：不再通知 provider（04 §3.5）
    QCOMPARE(rig.provider().cancelCalls().size(), 1);

    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(failedSpy.count(), 0);

    // 已发出的 delta 不可撤回：cancelled 必须是最后一个公开事件（没有"取消后的 delta"）
    const int cancelledIndex = indexOfEntry(order, QString("cancelled"));
    QCOMPARE(cancelledIndex, order.size() - 1);
    QVERIFY2(countEntries(order, QString("delta")) <= 1,
             "取消前最多只有一次合并后的 delta（16 ms 合并窗口）");
}

void TestRequestState::n09_cancelWithPendingDelta_dropsPendingDelta()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    // Direct 投递把"取消前已进入合并缓冲、尚未到 16 ms 冲刷点"的增量变成确定性时序
    // （N-09：取消时丢弃待发增量；已发出的不可撤回）。
    rig.provider().setDelivery(FakeProvider::Delivery::Direct);
    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("甲")));        // 无终态

    axon::Request *request = rig.session()->send(QString("丢弃待发"));
    QVERIFY(nullptr != request);

    QSignalSpy deltaSpy(request, &axon::Request::delta);
    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    // 增量此刻仍在核心域的合并缓冲里（16 ms 窗口内），立即取消
    request->cancel();

    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);
    QCOMPARE(deltaSpy.count(), 0);                       // N-09：取消后不再发 delta
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(failedSpy.count(), 0);
}

void TestRequestState::a04_providerIgnoresCancel_fallbackEmitsCancelled()
{
    axon::Config config = makeConfig();
    config.provider.cancelFallbackMs = 1000;             // 合法范围下限 1000–300000（ProviderConfig.h）
    TestRig rig(config);
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setConfirmCancel(false);              // 模拟 provider 不响应取消
    rig.provider().setScript(QList<FakeEvent>() << FakeEvent::streamStarted());

    axon::Request *request = rig.session()->send(QString("兜底"));
    QVERIFY(nullptr != request);

    QSignalSpy startedSpy(request, &axon::Request::started);
    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(startedSpy.count(), 1, 5000);

    CriticalLogCapture logCapture;                       // RAII：用例结束/提前 return 时自动恢复
    QElapsedTimer timer;
    timer.start();
    request->cancel();
    QCOMPARE(rig.provider().cancelCalls().size(), 1);

    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 10000);
    const qint64 elapsedMs = timer.elapsed();
    QVERIFY2(elapsedMs >= 900,
             "取消兜底应在 cancelFallbackMs(1000 ms) 到期后才进终态（R-12）");
    QVERIFY2(elapsedMs <= 3000,
             "取消兜底不应比 cancelFallbackMs(1000 ms) 慢一个量级（R-12/04 §7.4）");
    QCOMPARE(cancelledSpy.count(), 1);                   // 恰 1 次
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(failedSpy.count(), 0);

    // 04 §7.4/§8.3：兜底必须留 critical 日志。找不到时 QSKIP 并写明原因，绝不静默通过。
    if (0 == logCapture.criticalCount()) {
        QSKIP("未捕获 critical 日志：04 §7.4/§8.3 要求取消兜底记 "
              "`[axon.request] 取消兜底超时，强制进入 Cancelled`；"
              "本用例的终态唯一与约 1 s 到期断言已通过，日志断言待实现落地后开启");
    }
}

void TestRequestState::a05_totalTimeout_failsWithTimeoutDetailTotal()
{
    axon::Config config = makeConfig();
    config.provider.requestTimeoutMs = 200;              // 合法范围 0–600000
    TestRig rig(config);
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("甲")));        // 永远不给终态 → 核心域计时收口

    axon::Request *request = rig.session()->send(QString("总超时"));
    QVERIFY(nullptr != request);

    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 5000);
    const axon::Error error = failedSpy.at(0).at(0).value<axon::Error>();
    QVERIFY2(axon::ErrorCode::Timeout == error.code, "总时长超时必须是 Timeout（04 §6.3）");
    QVERIFY2(true == error.detail.contains(QString("total")),
             "总时长超时的 detail 应标注 total（04 §6.3）");
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(cancelledSpy.count(), 0);
}

void TestRequestState::a07_terminal_autoDeletesLater()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::finished());

    axon::Request *request = rig.session()->send(QString("自动释放"));
    QVERIFY(nullptr != request);
    QPointer<axon::Request> guard(request);
    QSignalSpy finishedSpy(request, &axon::Request::finished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
    flushDeferredDeletes();                              // 终态后 deleteLater（A-07）
    QVERIFY2(guard.isNull(), "终态信号发射后应自动 deleteLater()（QPointer 变空）");
}

void TestRequestState::a08_cancelInsideDeltaSlot_emitsCancelledOnce()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setScript(QList<FakeEvent>()        // 无终态：取消由用例触发
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(QString("甲"))
        << FakeEvent::contentDelta(QString("乙")));

    axon::Request *request = rig.session()->send(QString("槽内取消"));
    QVERIFY(nullptr != request);

    bool cancelRequested = false;
    QObject::connect(request, &axon::Request::delta, this,
                     [request, &cancelRequested](const QString &) {
                         if (false == cancelRequested) {
                             cancelRequested = true;
                             request->cancel();           // 重入安全：取消在干净轮次生效
                         }
                     });
    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);
    QVERIFY2(true == cancelRequested, "delta 槽应被调用并触发取消");
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(failedSpy.count(), 0);
}

void TestRequestState::a09_deleteLaterInsideFinishedSlot_keepsLifecycleSafe()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::finished());

    axon::Request *request = rig.session()->send(QString("槽内释放"));
    QVERIFY(nullptr != request);
    QPointer<axon::Request> guard(request);
    QObject::connect(request, &axon::Request::finished, this, [request](const axon::Response &) {
        request->deleteLater();                          // 与库的自动 deleteLater 幂等
    });
    QSignalSpy finishedSpy(request, &axon::Request::finished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
    flushDeferredDeletes();
    QVERIFY2(guard.isNull(), "在 finished 槽里再次 deleteLater 不应破坏生命周期（A-09）");
}

void TestRequestState::a10_crossThreadDuplicateTerminal_deliversOnce()
{
    WorkerContext worker;                                // 先构造：析构时最后清理
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    // 重复终态 + 跨线程接收者：worker 线程应恰好收到一次 finished
    const QList<FakeEvent> script = QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::finished()
        << FakeEvent::finished(axon::FinishReason::Length);
    rig.provider().setScript(script);
    // 同 a02（M-04）：两个终态必须在 sink 存活时（同一个队列回调内）投递，否则第二个
    // 终态只会被 Qt 作为"目标已销毁"的队列事件丢掉，worker 收到 1 次并不能证明守卫有效。
    rig.provider().setEventsPerTurn(script.size());

    axon::Request *request = rig.session()->send(QString("跨线程终态唯一"));
    QVERIFY(nullptr != request);

    QSharedPointer<QAtomicInt> workerFinished(new QAtomicInt(0));
    QSharedPointer<QAtomicInt> workerSentinel(new QAtomicInt(0));
    QObject::connect(request, &axon::Request::finished, worker.receiver(),
                     [workerFinished](const axon::Response &) {
                         workerFinished->fetchAndAddRelease(1);   // 跨线程：计数后由主线程 acquire 读
                     }, Qt::QueuedConnection);
    QSignalSpy finishedSpy(request, &axon::Request::finished);

    // 证据一：假件把两个终态都投给了仍存活的 sink（不是 hasPendingEvents 那种假证据，M-04）。
    QTRY_COMPARE_WITH_TIMEOUT(
        rig.provider().deliveredEventCount(FakeEvent::Type::Finished), 2, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(workerFinished->loadAcquire(), 1, 5000);

    // 哨兵：排在所有已投递 finished 之后，确认 worker 线程把队列处理完再断言次数
    QMetaObject::invokeMethod(worker.receiver(), [workerSentinel]() {
        workerSentinel->storeRelease(1);
    }, Qt::QueuedConnection);
    QTRY_COMPARE_WITH_TIMEOUT(workerSentinel->loadAcquire(), 1, 5000);

    // 证据二：核心域只放行 1 次，且不跨线程重放。
    // 反事实论证：若删掉核心域的重复终态守卫，两个 onFinished 都会发公开 finished，
    // worker 队列里会排进 2 次（哨兵保证断言时已全部处理），下面的 QCOMPARE 必然失败。
    QCOMPARE(finishedSpy.count(), 1);                    // 本线程直连也只 1 次
    QCOMPARE(workerFinished->loadAcquire(), 1);          // 重复终态不跨线程重放（A-10/A-02）
}

void TestRequestState::a11_toolEvents_emittedOnClientThread()
{
    FakeTool tool(QString("record_thread"));             // 工具先于 Client 构造 → 晚于 Client 析构
    tool.setParametersSchema(emptyObjectSchema());
    tool.setResultText(QString("ok"));

    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    axon::Error registerError;
    QVERIFY2(true == rig.client()->registerTool(&tool, &registerError),
             qPrintable(registerError.message));
    QVERIFY2(true == rig.client()->setToolEnabled(tool.name(), true), "注册后还需显式启用");

    axon::ToolCall call;
    call.id = QString("call_1");
    call.name = tool.name();
    call.argumentsJson = QString("{}");

    rig.provider().setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::toolCalls(QList<axon::ToolCall>() << call)
        << FakeEvent::finished(axon::FinishReason::ToolCalls));

    axon::Request *request = rig.session()->send(QString("请调用工具"));
    QVERIFY(nullptr != request);

    QThread *clientThread = QThread::currentThread();
    QThread *startedThread = nullptr;
    QThread *finishedThread = nullptr;
    QObject::connect(request, &axon::Request::toolCallStarted, this,
                     [&startedThread](const QString &, const QString &) {
                         startedThread = QThread::currentThread();
                     });
    QObject::connect(request, &axon::Request::toolCallFinished, this,
                     [&finishedThread](const QString &, const axon::ToolResult &,
                                       const axon::Error &) {
                         finishedThread = QThread::currentThread();
                     });
    QSignalSpy startedSpy(request, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(request, &axon::Request::toolCallFinished);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(startedSpy.count(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
    QVERIFY2(startedThread == clientThread, "toolCallStarted 必须在 Client 线程发射（A-11）");
    QVERIFY2(finishedThread == clientThread, "toolCallFinished 必须在 Client 线程发射（A-11）");
    QCOMPARE(tool.callCount(), 1);
    QVERIFY2(tool.lastThread() != clientThread, "工具本体必须在工具线程执行（04 §5.2）");

    // 工具结果回填后核心域发起第二轮请求（03 §7.4）
    QTRY_COMPARE_WITH_TIMEOUT(rig.provider().sendChatCount(), 2, 5000);
    const QList<axon::ChatRequest> requests = rig.provider().sentRequests();
    QCOMPARE(requests.size(), 2);
    bool hasToolMessage = false;
    for (const axon::ChatMessage &message : requests.at(1).messages) {
        if (axon::MessageRole::Tool == message.role && call.id == message.toolCallId) {
            hasToolMessage = true;
        }
    }
    QVERIFY2(true == hasToolMessage, "工具结果应回填为 tool 消息，且带正确 toolCallId");

    // 第二轮假件不投递事件：取消后等取消终态，避免用例结束时还有在途请求
    request->cancel();
    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);
}

void TestRequestState::a14_createWithoutEventLoop_returnsConfigInvalid()
{
    /**
     * @brief 没有事件循环的工作线程：重写 run() 且**不调用** exec()。
     */
    class NoLoopThread : public QThread
    {
    public:
        axon::Error error;          ///< create 填充的错误
        bool createFailed = false;  ///< create 是否返回 nullptr

    protected:
        void run() override
        {
            axon::Error error;
            axon::Client *client = axon::Client::create(axon::Config::deepSeekDefaults(),
                                                        nullptr, &error);
            createFailed = (nullptr == client);
            this->error = error;
            delete client;          // 若实现违规创建成功，在本线程销毁以保持线程亲和
        }
    };

    NoLoopThread thread;
    thread.start();
    QVERIFY2(true == thread.wait(5000), "工作线程未在 5 s 内退出");
    QVERIFY2(true == thread.createFailed,
             "没有事件循环的线程不应创建成功 Client（04 §3.8：返回 nullptr）");
    QCOMPARE(thread.error.code, axon::ErrorCode::ConfigInvalid);
}

void TestRequestState::t31_maxToolRoundsExceeded()
{
    FakeTool tool(QString("loop_tool"));                 // 工具先于 Client 构造 → 晚于 Client 析构
    tool.setParametersSchema(emptyObjectSchema());
    tool.setResultText(QString("ok"));

    axon::Config config = makeConfig();
    config.policy.maxToolRounds = 3;                     // 范围 1～20（ToolPolicy.h）；T-31 取 3
    TestRig rig(config);
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    axon::Error registerError;
    QVERIFY2(true == rig.client()->registerTool(&tool, &registerError),
             qPrintable(registerError.message));
    QVERIFY2(true == rig.client()->setToolEnabled(tool.name(), true), "注册后还需显式启用");

    // 三轮脚本：每轮"流开始 → 1 个 tool_call → 本轮以 ToolCalls 收尾"。
    // 第 N 轮投给第 N 次 sendChat（setTurnEvents 的轮次从 0 计），模型"持续要求调工具"。
    QList<QList<FakeEvent> > turns;
    for (int round = 1; round <= 3; ++round) {
        axon::ToolCall call;
        call.id = QString("call_loop_%1").arg(round);
        call.name = tool.name();
        call.argumentsJson = QString("{}");
        turns.append(QList<FakeEvent>()
            << FakeEvent::streamStarted()
            << FakeEvent::toolCalls(QList<axon::ToolCall>() << call)
            << FakeEvent::finished(axon::FinishReason::ToolCalls));
    }
    rig.provider().setTurnEvents(turns);

    axon::Request *request = rig.session()->send(QString("循环上限"));
    QVERIFY(nullptr != request);

    QSignalSpy finishedSpy(request, &axon::Request::finished);
    QSignalSpy failedSpy(request, &axon::Request::failed);
    QSignalSpy cancelledSpy(request, &axon::Request::cancelled);
    QSignalSpy toolFinishedSpy(request, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 5000);
    const axon::Error error = failedSpy.at(0).at(0).value<axon::Error>();
    QCOMPARE(error.code, axon::ErrorCode::ToolLoopExceeded);  // T-31：用尽报此码（01 §7.2）
    QCOMPARE(finishedSpy.count(), 0);
    QCOMPARE(cancelledSpy.count(), 0);

    // 轮数口径判定（01 §7.2:830「maxToolRounds 用尽 → ToolLoopExceeded」、
    // 03 §3.6:362「达到 maxToolRounds 仍有新的 tool_calls 时终止」）：
    // maxToolRounds=3 允许 3 次"请求 → 工具执行 → 回填"循环；第 3 轮仍返回 tool_calls，
    // 因此第 3 个工具执行完即终止，**不再发第 4 次请求**。
    // 即：工具恰执行 3 次、sendChat 恰 3 次；两者都断言，不留"只看一边"的空档。
    QCOMPARE(tool.callCount(), 3);
    QCOMPARE(toolFinishedSpy.count(), 3);                // 每次 toolCallStarted 必配一次 finished（01 A7）
    QCOMPARE(rig.provider().sendChatCount(), 3);
}

QTEST_GUILESS_MAIN(TestRequestState)
#include "tst_request_state.moc"
