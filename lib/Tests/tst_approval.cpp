/**
 * @file   tst_approval.cpp
 * @brief  宿主确认应答所有权（A-16）与 Client 级工具链路（T-01～T-06、T-24、T-25、T-27、T-30、
 *         T-33）契约测试（阶段 3，测试先行）。
 *
 * 设计依据：04 分册 §8.3 A-16 / §8.5（阶段 3 必须落地的六类用例）、
 *           03 分册 §4.4（启用判定流程）、§5.5.2（R-10 所有权）、§7.4（工具事件）、
 *           §8.3（T-01～T-36）、主文档 §10.2。
 *
 * 为什么确认链路在本文件而不是执行器（阶段 3 评审 M-02 的返工点）：
 * - 03 §7.4：被校验/策略拦下的调用**不发** `toolCallStarted`，直接回填错误；
 * - 确认是 Request/Client 层的异步链路（等宿主应答、超时、取消都发生在 Client 线程的事件循环里）；
 * - `src/core/ToolExecutor.h`（主文档 §11.1 登记）只做"同步执行 + 错误收口"，不请求确认、
 *   不等待宿主，因此 `tst_tools_shell.cpp` 里"栈内等确认/超时"的用例已移除，改由本文件
 *   用公开 API（`Client::setToolApprovalHandler` + `Request::toolApprovalRequested`）覆盖。
 *
 * 覆盖表（用例名 ↔ 设计编号）：
 * | 编号 | 用例 |
 * | --- | --- |
 * | A-16 第 1 项 | a16_approvalRequested_onClientThread（线程 + 载荷） |
 * | A-16 第 2 项 | a16_approve_executesExactlyOnce、a16_reject_deniesExecution |
 * | A-16 第 3 项 | a16_duplicateComplete_countsOnce |
 * | A-16 第 4 项 | a16_timeout_releasesReply（confirmationTimeoutMs=1000） |
 * | A-16 第 5 项 | a16_cancelWhileWaiting_releasesReplyAndLateReplyIgnored |
 * | A-16 第 6 项 | a16_noHandler_deniesImmediately |
 * | A-16 第 7 项 | a16_crossThreadReceiver_getsToolCallInfo |
 * | T-01～T-06 | t01_…～t06_…（暴露面、禁用、未注册、参数校验） |
 * | T-24 | t24_threeToolCalls_pairedInRequestOrder |
 * | T-25 | t25_cancelAll_marksToolCancelled（含 Session::cancelAll） |
 * | T-27 | t27_emptyApiKey_failsBeforeRequest（空密钥 → ConfigMissingApiKey） |
 * | T-30 | t30_unregisterWhileBusy_noCrash |
 * | T-33 | t33_osInfo_metadataAndResultFields（03 §8.3 阶段 3 增补行） |
 *
 * 明确未覆盖（有文件内依据，非静默遗漏）：
 * - **T-26 日志脱敏**：需要真实文件/命令现场，落在 `tst_tools_file.cpp`（同一评审 M-03 项）。
 * - **T-31 工具循环上限**：已由 `tst_request_state.cpp` 的 `t31_maxToolRoundsExceeded` 覆盖
 *   （`FakeLlmProvider::setTurnEvents` 逐轮投递 `tool_calls`，第 N 轮脚本 = 第 N 次 sendChat），
 *   本文件不重复同一契约。
 *
 * 约束：完全不联网（FakeLlmProvider 直接投递事件）；不 sleep（等待一律 `QTRY_*`）；
 *       围栏用 QTemporaryDir；危险命令只做判定，不真执行。
 *
 * 阶段 4 落地签名（测试先行契约；实现若调整，须同步本文件并在评审记录中说明）：
 * ```cpp
 * // src/adapter/tools/OsInfoTool.h（T-33）
 * namespace axon {
 * class OsInfoTool : public Tool
 * {
 * public:
 *     explicit OsInfoTool(const ToolsConfig::OsInfo &config);
 *     // 其余为 Tool 端口实现；参数：无（Schema 必须是 {"type":"object","properties":{}}）
 *     // 结果：text 为可读文本；meta 至少含 os / version / arch，
 *     //       includeHostName=true 时才多出 hostName（默认 false，不暴露可识别信息）
 * };
 * }
 * ```
 *
 * 本文件**未编译验证**（阶段 3 仓库无 Qt 套件，见 AGENTS.md §3.1）；实现落地后由
 * `ctest -C Debug -R tst_approval` 驱动。
 */
#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QMetaType>
#include <QtCore/QMutex>
#include <QtCore/QMutexLocker>
#include <QtCore/QScopedPointer>
#include <QtCore/QStringList>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtCore/QVariant>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#include <Axon/Client.h>
#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/Request.h>
#include <Axon/Session.h>
#include <Axon/Tool.h>
#include <Axon/Types.h>

#include "fake/FakeApprovalHandler.h"
#include "fake/FakeLlmProvider.h"
#include "fake/FakeTool.h"

// 阶段 4 落地：os_info 内置工具的私有头（T-33）。由 Tests/CMakeLists 统一 include 路径。
#include "../Axon/src/adapter/tools/OsInfoTool.h"

namespace {

/// 假 provider 的短别名
typedef axon::testing::FakeLlmProvider FakeProvider;

/// 脚本事件的短别名
typedef FakeProvider::Event FakeEvent;

/// 假工具（记录调用次数/参数/线程，支持延迟/抛异常/阻塞）
typedef axon::testing::FakeTool FakeTool;

/// 假确认处理器（按行为允许/拒绝/不应答/重复应答）
typedef axon::testing::FakeApprovalHandler FakeApprovalHandler;

/**
 * @brief 构造测试配置：DeepSeek 预设 + 关闭"整轮总时长" + 占位密钥。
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
 * @brief 构造"每次 shell 都要宿主确认"的测试配置。
 * @param timeoutMs 确认超时（毫秒）；默认 30000，超时用例取合法下限 1000
 * @return 配置值对象
 */
axon::Config makeConfirmConfig(int timeoutMs = 30000)
{
    axon::Config config = makeConfig();
    config.policy.requireConfirmationForShell = true;
    config.policy.confirmationTimeoutMs = timeoutMs;
    return config;
}

/**
 * @brief 无参工具的合法参数 Schema。
 * @return `{"type":"object","properties":{}}`（Tool.h：不得返回空对象）
 */
QJsonObject emptyObjectSchema()
{
    QJsonObject schema;
    schema.insert(QString("type"), QString("object"));
    schema.insert(QString("properties"), QJsonObject());
    return schema;
}

/**
 * @brief 要求 path 必填的参数 Schema（T-05/T-06 用）。
 * @return JSON Schema 子集
 */
QJsonObject pathSchema()
{
    QJsonObject pathProperty;
    pathProperty.insert(QString("type"), QString("string"));

    QJsonObject properties;
    properties.insert(QString("path"), pathProperty);

    QJsonArray required;
    required.append(QString("path"));

    QJsonObject schema;
    schema.insert(QString("type"), QString("object"));
    schema.insert(QString("properties"), properties);
    schema.insert(QString("required"), required);
    return schema;
}

/**
 * @brief 构造一次工具调用（模型侧的 tool_calls 元素）。
 * @param id             调用 ID
 * @param toolName       工具名
 * @param argumentsJson  参数 JSON 文本（字符串形态，与线上协议一致）
 * @return 值对象
 */
axon::ToolCall makeCall(const QString &id, const QString &toolName, const QString &argumentsJson)
{
    axon::ToolCall call;
    call.id = id;
    call.name = toolName;
    call.argumentsJson = argumentsJson;
    return call;
}

/**
 * @brief 脚本化"一轮工具调用"：流开始 → tool_calls → 终态 ToolCalls。
 * @param[out] pProvider 假 provider
 * @param[in]  calls     本轮的工具调用列表
 */
void scriptToolRound(FakeProvider *pProvider, const QList<axon::ToolCall> &calls)
{
    pProvider->setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::toolCalls(calls)
        << FakeEvent::finished(axon::FinishReason::ToolCalls));
}

/**
 * @brief 脚本化"一轮纯文本回复"（用于暴露面/配置类用例，让请求能正常结束）。
 * @param[out] pProvider 假 provider
 * @param[in]  text      正文
 */
void scriptTextRound(FakeProvider *pProvider, const QString &text)
{
    pProvider->setScript(QList<FakeEvent>()
        << FakeEvent::streamStarted()
        << FakeEvent::contentDelta(text)
        << FakeEvent::finished());
}

/**
 * @brief 注册并启用一个工具。
 * @param[out] pClient 客户端
 * @param[out] pTool   工具
 * @return true 表示两步都成功
 */
bool registerAndEnable(axon::Client *pClient, axon::Tool *pTool)
{
    axon::Error error;
    if (false == pClient->registerTool(pTool, &error))
    {
        return false;
    }
    return pClient->setToolEnabled(pTool->name(), true);
}

/**
 * @brief 收尾：取消在途请求并等 `cancelled` 终态。
 *
 * 假 provider 不为"工具回填后的第二轮"投递事件，因此工具用例结束时请求仍在途；
 * 取消掉可以避免用例之间残留请求（终态唯一、自动 deleteLater）。
 * @param[out] pRequest 请求（可为 nullptr）
 * @param[in]  timeoutMs 等待上限（毫秒）
 */
void cancelAndWait(axon::Request *pRequest, int timeoutMs = 10000)
{
    if (nullptr == pRequest)
    {
        return;
    }
    if (false == pRequest->isActive())
    {
        return;
    }

    QSignalSpy cancelledSpy(pRequest, &axon::Request::cancelled);
    pRequest->cancel();
    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, timeoutMs);
}

/**
 * @brief 从工具定义列表里取工具名清单（便于 QCOMPARE 阅读失败信息）。
 * @param specs 工具定义列表
 * @return 名称列表
 */
QStringList toolNames(const QList<axon::ToolSpec> &specs)
{
    QStringList names;
    for (const axon::ToolSpec &spec : specs)
    {
        names.append(spec.name);
    }
    return names;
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
        if (false == m_client.isNull())
        {
            m_session = m_client->createSession();
        }
    }

    /// 假 provider（脚本从这里设置）
    FakeProvider &provider() { return m_provider; }

    /// 客户端（create 失败时为 nullptr）
    axon::Client *client() const { return m_client.data(); }

    /// 会话（Client 创建成功时非空）
    axon::Session *session() const { return m_session; }

    /// create 的失败原因
    const axon::Error &error() const { return m_error; }

private:
    FakeProvider m_provider;               ///< 假 provider（先于 Client 构造，晚于 Client 析构）
    QScopedPointer<axon::Client> m_client; ///< 客户端唯一所有权
    axon::Session *m_session = nullptr;    ///< 会话（归 Client 所有，裸指针借用）
    axon::Error m_error;                   ///< create 失败原因
};

/**
 * @brief 跨线程接收者：记录 `toolApprovalRequested` 的送达次数/线程/载荷。
 *
 * 数据由工作线程写、测试线程读，用 QMutex 保护（04 §8.4：跨线程断言不依赖内存序猜测）。
 */
class ApprovalReceiver : public QObject
{
public:
    /**
     * @brief 槽：记录一次确认请求。
     * @param info 载荷（值类型，可跨线程传递）
     */
    void onApprovalRequested(const axon::ToolCallInfo &info)
    {
        QMutexLocker locker(&m_mutex);
        ++m_count;
        m_pThread = QThread::currentThread();
        m_lastInfo = info;
    }

    /// 收到的次数
    int count() const
    {
        QMutexLocker locker(&m_mutex);
        return m_count;
    }

    /// 收到回调时所在线程
    QThread *observedThread() const
    {
        QMutexLocker locker(&m_mutex);
        return m_pThread;
    }

    /// 最近一次载荷
    axon::ToolCallInfo lastInfo() const
    {
        QMutexLocker locker(&m_mutex);
        return m_lastInfo;
    }

private:
    mutable QMutex m_mutex;         ///< 保护下列字段（工作线程写、测试线程读）
    int m_count = 0;                ///< 收到次数
    QThread *m_pThread = nullptr;   ///< 回调线程
    axon::ToolCallInfo m_lastInfo;  ///< 最近一次载荷
};

} // namespace

/**
 * @brief 确认应答所有权与 Client 级工具链路契约测试类。
 */
class TestApproval : public QObject
{
    Q_OBJECT

private slots:
    /// 建临时围栏（供 T-02/T-03 的 file_read 用例）
    void init();

    /// 清理临时围栏
    void cleanup();

    // ---------------- A-16：确认应答所有权（04 §8.3/§8.5） ----------------

    /// A-16 第 1 项：toolApprovalRequested 在 Client 线程发射，载荷正确
    void a16_approvalRequested_onClientThread();

    /// A-16 第 2 项（允许）：complete(true) → 工具恰执行 1 次
    void a16_approve_executesExactlyOnce();

    /// A-16 第 2 项（拒绝）：complete(false) → 不执行、ToolConfirmationDenied
    void a16_reject_deniesExecution();

    /// A-16 第 3 项：complete() 连调两次只生效一次
    void a16_duplicateComplete_countsOnce();

    /// A-16 第 4 项：confirmationTimeoutMs=1000 不应答 → ToolConfirmationTimeout + reply 释放
    void a16_timeout_releasesReply();

    /// A-16 第 5 项：等待确认期间 cancel() → cancelled 终态、reply 释放、迟到应答被忽略
    void a16_cancelWhileWaiting_releasesReplyAndLateReplyIgnored();

    /// A-16 第 6 项：未挂 handler → 立即 ToolConfirmationDenied
    void a16_noHandler_deniesImmediately();

    /// A-16 第 7 项：接收者在别的线程仍收到（ToolCallInfo 元类型按值跨线程）
    void a16_crossThreadReceiver_getsToolCallInfo();

    // ---------------- T-01～T-06：暴露面、禁用、未注册、参数校验 ----------------

    /// T-01：默认配置不暴露任何工具
    void t01_defaultConfig_exposesNoTools();

    /// T-02：被 tools.disabled 排除的工具不暴露
    void t02_disabledTool_notExposed();

    /// T-03：禁用工具被调用 → ToolDisabled，不发 Started
    void t03_disabledTool_callRejected();

    /// T-04：未注册工具被调用 → ToolNotFound
    void t04_unknownTool_callRejected();

    /// T-05：缺 path → ToolInvalidArguments，工具未执行
    void t05_missingArgument_rejected();

    /// T-06：path 类型错 → ToolInvalidArguments
    void t06_wrongArgumentType_rejected();

    // ---------------- T-24/T-25/T-27/T-30 ----------------

    /// T-24：3 个 tool_calls（并发 2）→ Started/Finished 成对、回填顺序 = 请求顺序
    void t24_threeToolCalls_pairedInRequestOrder();

    /// T-25：Session::cancelAll() → 工具终态 ToolCancelled，历史不追加 tool 消息
    void t25_cancelAll_marksToolCancelled();

    /// T-27：空密钥 → 首次请求前本地失败（ConfigMissingApiKey），不发请求
    void t27_emptyApiKey_failsBeforeRequest();

    /// T-30：在途调用时 isToolBusy 为 true，注销不崩溃、不再分发
    void t30_unregisterWhileBusy_noCrash();

    // ---------------- T-33：os_info 契约（03 §8.3 增补行） ----------------

    /// T-33：os_info 的名称/描述/参数 Schema/结果字段（os/version/arch）
    void t33_osInfo_metadataAndResultFields();

private:
    QScopedPointer<QTemporaryDir> m_pTempDir;  ///< 每个用例独立的临时围栏
};

void TestApproval::init()
{
    m_pTempDir.reset(new QTemporaryDir());
    QVERIFY2(m_pTempDir->isValid(), "无法创建 QTemporaryDir，测试无法隔离");
}

void TestApproval::cleanup()
{
    m_pTempDir.reset();
}

void TestApproval::a16_approvalRequested_onClientThread()
{
    FakeTool tool(QString("shell_exec"));
    tool.setResultText(QString("shell-ok"));

    TestRig rig(makeConfirmConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    FakeApprovalHandler handler(FakeApprovalHandler::Behavior::Approve);
    rig.client()->setToolApprovalHandler(&handler);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_1"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);

    const QThread *pClientThread = QThread::currentThread();
    axon::ToolCallInfo captured;
    QObject::connect(pRequest, &axon::Request::toolApprovalRequested, this,
                     [&captured](const axon::ToolCallInfo &info) {
                         captured = info;  // 值类型可拷贝，供回调返回后断言
                     });
    QSignalSpy approvalSpy(pRequest, &axon::Request::toolApprovalRequested);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(approvalSpy.count(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    QCOMPARE(1, handler.requestCount());
    QVERIFY2(handler.requestThread() == pClientThread,
             "requestApproval 必须在 Client 线程被调用（03 §5.5.2）");
    QCOMPARE(QString("shell_exec"), captured.toolName);
    QCOMPARE(QString("call_1"), captured.callId);
    QVERIFY2(false == captured.requestId.isEmpty(), "ToolCallInfo.requestId 必须非空（用于日志关联）");
    QVERIFY2(false == captured.reason.isEmpty(), "需确认时必须给出中文 reason（03 §5.5.2）");
    QCOMPARE(QString("echo hi"), captured.arguments.value(QString("command")).toString());
    QCOMPARE(1, tool.callCount());
    // 元类型由 Client 在创建时统一注册（04 §1.6）；跨线程队列连接与 QSignalSpy 都依赖它
    QVERIFY2(0 != QMetaType::type("axon::ToolCallInfo"),
             "Client::create 必须注册 axon::ToolCallInfo 元类型（04 §1.6）");

    cancelAndWait(pRequest);
}

void TestApproval::a16_approve_executesExactlyOnce()
{
    FakeTool tool(QString("shell_exec"));
    tool.setResultText(QString("shell-ok"));

    TestRig rig(makeConfirmConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    FakeApprovalHandler handler(FakeApprovalHandler::Behavior::Approve);
    rig.client()->setToolApprovalHandler(&handler);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_ok"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
    QCOMPARE(startedSpy.count(), 1);
    QCOMPARE(1, tool.callCount());

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::NoError, error.code);
    QCOMPARE(QString("call_ok"), finishedSpy.at(0).at(0).toString());

    cancelAndWait(pRequest);
}

void TestApproval::a16_reject_deniesExecution()
{
    FakeTool tool(QString("shell_exec"));

    TestRig rig(makeConfirmConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    FakeApprovalHandler handler(FakeApprovalHandler::Behavior::Reject);
    rig.client()->setToolApprovalHandler(&handler);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_deny"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolConfirmationDenied, error.code);
    QCOMPARE(0, tool.callCount());
    QCOMPARE(1, handler.requestCount());
    // 03 §7.4：被策略拦下的调用不发 Started，直接回填错误
    QCOMPARE(0, startedSpy.count());

    cancelAndWait(pRequest);
}

void TestApproval::a16_duplicateComplete_countsOnce()
{
    FakeTool tool(QString("shell_exec"));
    tool.setResultText(QString("shell-ok"));

    TestRig rig(makeConfirmConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    FakeApprovalHandler handler(FakeApprovalHandler::Behavior::ApproveTwice);
    rig.client()->setToolApprovalHandler(&handler);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_twice"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::NoError, error.code);
    // 重复 complete 只生效一次：不得重复执行、不得重复释放（03 §5.5.2 / A-16）
    QCOMPARE(1, tool.callCount());
    QCOMPARE(1, handler.requestCount());

    cancelAndWait(pRequest);
}

void TestApproval::a16_timeout_releasesReply()
{
    FakeTool tool(QString("shell_exec"));

    // 合法下限 1000 ms（ToolPolicy.h:42 契约 1000～300000）；不得再用 100 ms
    TestRig rig(makeConfirmConfig(1000));
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    FakeApprovalHandler handler(FakeApprovalHandler::Behavior::NoReply);
    rig.client()->setToolApprovalHandler(&handler);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_timeout"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    QElapsedTimer timer;
    timer.start();

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolConfirmationTimeout, error.code);
    QCOMPARE(0, tool.callCount());
    QCOMPARE(1, handler.requestCount());
    QCOMPARE(0, startedSpy.count());
    QVERIFY2(timer.elapsed() < 5000, "确认超时必须有界（confirmationTimeoutMs=1000，不得无限等待）");

    // R-10：超时后 reply 由库 deleteLater 释放（断言不假设一轮事件循环）
    QTRY_VERIFY_WITH_TIMEOUT(true == handler.replyDestroyed(), 5000);

    cancelAndWait(pRequest);
}

void TestApproval::a16_cancelWhileWaiting_releasesReplyAndLateReplyIgnored()
{
    FakeTool tool(QString("shell_exec"));

    // 确认超时用默认 30000，避免与"取消"用例互相干扰
    TestRig rig(makeConfirmConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    FakeApprovalHandler handler(FakeApprovalHandler::Behavior::NoReply);
    rig.client()->setToolApprovalHandler(&handler);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_cancel"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy approvalSpy(pRequest, &axon::Request::toolApprovalRequested);
    QSignalSpy cancelledSpy(pRequest, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(approvalSpy.count(), 1, 5000);
    QVERIFY2(nullptr != handler.lastReplyObject(),
             "ToolApprovalReply 的内部实现必须是 QObject（03 §5.5.2：走 deleteLater）");
    QVERIFY(false == handler.replyDestroyed());

    pRequest->cancel();

    // 迟到应答：cancel() 同步置位、deleteLater 尚未处理 → 此刻 reply 必须仍存活（R-10），
    // 这次 complete(true) 必须被丢弃（终态已定为 cancelled），工具不得执行
    QVERIFY2(true == handler.completeStored(true),
             "取消后 reply 应走 deleteLater：cancel() 返回时应答对象仍须存活（R-10）");

    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);
    QCOMPARE(0, tool.callCount());
    QTRY_VERIFY_WITH_TIMEOUT(true == handler.replyDestroyed(), 5000);
}

void TestApproval::a16_noHandler_deniesImmediately()
{
    FakeTool tool(QString("shell_exec"));

    TestRig rig(makeConfirmConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    // 显式置空：fail-closed（03 §5.5.2）
    rig.client()->setToolApprovalHandler(nullptr);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_nohandler"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    QElapsedTimer timer;
    timer.start();

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolConfirmationDenied, error.code);
    QCOMPARE(0, tool.callCount());
    QVERIFY2(timer.elapsed() < 2000, "未挂 handler 必须立即拒绝，不等确认超时");

    cancelAndWait(pRequest);
}

void TestApproval::a16_crossThreadReceiver_getsToolCallInfo()
{
    FakeTool tool(QString("shell_exec"));
    tool.setResultText(QString("shell-ok"));

    TestRig rig(makeConfirmConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    FakeApprovalHandler handler(FakeApprovalHandler::Behavior::Approve);
    rig.client()->setToolApprovalHandler(&handler);

    QThread worker;
    worker.setObjectName(QString("axon-test-approval-receiver"));
    worker.start();

    ApprovalReceiver receiver;
    receiver.moveToThread(&worker);

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_thread"), tool.name(), QString("{\"command\":\"echo hi\"}")));

    axon::Request *pRequest = rig.session()->send(QString("请执行命令"));
    QVERIFY(nullptr != pRequest);
    QObject::connect(pRequest, &axon::Request::toolApprovalRequested, &receiver,
                     &ApprovalReceiver::onApprovalRequested, Qt::QueuedConnection);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(receiver.count(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    QVERIFY2(receiver.observedThread() == &worker,
             "QueuedConnection 必须在接收者线程执行（ToolCallInfo 按值跨线程传递，04 §2.2）");
    QCOMPARE(QString("shell_exec"), receiver.lastInfo().toolName);
    QCOMPARE(QString("call_thread"), receiver.lastInfo().callId);

    // 收尾：先把接收者移回测试线程再销毁，避免跨线程析构 QObject（04 §8.4）
    receiver.moveToThread(QThread::currentThread());
    cancelAndWait(pRequest);
    worker.quit();
    QVERIFY2(true == worker.wait(5000), "工作线程必须在 5 s 内退出（04 §8.4 第 5 条）");
}

void TestApproval::t01_defaultConfig_exposesNoTools()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    // 默认最小工具集：一个都不暴露
    QVERIFY2(true == rig.client()->availableTools().isEmpty(),
             "默认配置下 availableTools() 必须为空（03 §8.3 T-01）");

    scriptTextRound(&rig.provider(), QString("hello"));
    axon::Request *pRequest = rig.session()->send(QString("你好"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy finishedSpy(pRequest, &axon::Request::finished);
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const QList<axon::ChatRequest> requests = rig.provider().sentRequests();
    QCOMPARE(1, requests.size());
    QVERIFY2(true == requests.at(0).tools.isEmpty(), "无可用工具时请求不得带 tools（03 §3.5 第 1 条）");
}

void TestApproval::t02_disabledTool_notExposed()
{
    // 对照组：开启 file_read 且围栏可用 → 暴露
    axon::Config enabled = makeConfig();
    enabled.tools.workspaceRoot = QDir(m_pTempDir->path()).absolutePath();
    enabled.tools.fileRead.enabled = true;

    TestRig enabledRig(enabled);
    QVERIFY2(nullptr != enabledRig.client(), qPrintable(enabledRig.error().message));
    QVERIFY2(true == toolNames(enabledRig.client()->availableTools()).contains(QString("file_read")),
             "启用且围栏可用时 file_read 必须暴露（03 §4.2）");

    // 被测组：tools.disabled 优先级最高 → 不暴露、不进请求
    axon::Config disabled = enabled;
    disabled.tools.disabled = QStringList() << QString("file_read");

    TestRig disabledRig(disabled);
    QVERIFY2(nullptr != disabledRig.client(), qPrintable(disabledRig.error().message));
    QVERIFY2(false == toolNames(disabledRig.client()->availableTools()).contains(QString("file_read")),
             "tools.disabled 里的工具不得暴露（03 §4.2/T-02）");

    scriptTextRound(&disabledRig.provider(), QString("ok"));
    axon::Request *pRequest = disabledRig.session()->send(QString("你好"));
    QVERIFY(nullptr != pRequest);
    QSignalSpy finishedSpy(pRequest, &axon::Request::finished);
    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const QList<axon::ChatRequest> requests = disabledRig.provider().sentRequests();
    QCOMPARE(1, requests.size());
    QVERIFY2(true == requests.at(0).tools.isEmpty(), "被排除的工具不得进入请求 tools 字段（T-02）");
}

void TestApproval::t03_disabledTool_callRejected()
{
    axon::Config config = makeConfig();
    config.tools.workspaceRoot = QDir(m_pTempDir->path()).absolutePath();
    config.tools.fileRead.enabled = true;
    config.tools.disabled = QStringList() << QString("file_read");

    TestRig rig(config);
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    // 模型"幻觉"调用一个被禁用的工具：必须被实时校验拒绝（03 §4.3 执行用实时状态）
    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_disabled"), QString("file_read"), QString("{\"path\":\"a.txt\"}")));

    axon::Request *pRequest = rig.session()->send(QString("读一下 a.txt"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolDisabled, error.code);
    QCOMPARE(0, startedSpy.count());
    // 围栏内不存在 a.txt：即使实现违规执行也会得到 ToolFileNotFound，而不是拒绝码
    QVERIFY2(false == QFile::exists(QDir(m_pTempDir->path()).absoluteFilePath(QString("a.txt"))),
             "被禁用工具的调用不得产生任何文件副作用");

    cancelAndWait(pRequest);
}

void TestApproval::t04_unknownTool_callRejected()
{
    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_unknown"), QString("no_such_tool"), QString("{}")));

    axon::Request *pRequest = rig.session()->send(QString("调用不存在的工具"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolNotFound, error.code);
    QCOMPARE(0, startedSpy.count());

    cancelAndWait(pRequest);
}

void TestApproval::t05_missingArgument_rejected()
{
    FakeTool tool(QString("query_tool"));
    tool.setParametersSchema(pathSchema());

    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    // Schema 要求 path 必填，模型却给了空对象
    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_missing"), tool.name(), QString("{}")));

    axon::Request *pRequest = rig.session()->send(QString("调用工具但不给参数"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolInvalidArguments, error.code);
    QCOMPARE(0, tool.callCount());
    QCOMPARE(0, startedSpy.count());

    cancelAndWait(pRequest);
}

void TestApproval::t06_wrongArgumentType_rejected()
{
    FakeTool tool(QString("query_tool"));
    tool.setParametersSchema(pathSchema());

    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    // path 应为 string，模型给了数字
    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_wrongtype"), tool.name(), QString("{\"path\":123}")));

    axon::Request *pRequest = rig.session()->send(QString("调用工具但参数类型错"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolInvalidArguments, error.code);
    QCOMPARE(0, tool.callCount());

    cancelAndWait(pRequest);
}

void TestApproval::t24_threeToolCalls_pairedInRequestOrder()
{
    FakeTool toolA(QString("tool_a"));
    FakeTool toolB(QString("tool_b"));
    FakeTool toolC(QString("tool_c"));

    axon::Config config = makeConfig();
    config.tools.maxParallelCalls = 2;  // T-24 的"并发 2"

    TestRig rig(config);
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &toolA));
    QVERIFY(true == registerAndEnable(rig.client(), &toolB));
    QVERIFY(true == registerAndEnable(rig.client(), &toolC));

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_a"), toolA.name(), QString("{}"))
        << makeCall(QString("call_b"), toolB.name(), QString("{}"))
        << makeCall(QString("call_c"), toolC.name(), QString("{}")));

    axon::Request *pRequest = rig.session()->send(QString("一次调用三个工具"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);

    // 回填完成后核心域发起第二轮请求（03 §7.4）：用 sendChatCount 作为"三个都回填完"的屏障
    QTRY_COMPARE_WITH_TIMEOUT(rig.provider().sendChatCount(), 2, 5000);

    QCOMPARE(3, startedSpy.count());
    QCOMPARE(3, finishedSpy.count());
    QCOMPARE(1, toolA.callCount());
    QCOMPARE(1, toolB.callCount());
    QCOMPARE(1, toolC.callCount());

    // Started/Finished 成对：每个 callId 各出现一次
    QStringList startedIds;
    for (int index = 0; index < startedSpy.count(); ++index)
    {
        startedIds.append(startedSpy.at(index).at(0).toString());
    }
    QStringList finishedIds;
    for (int index = 0; index < finishedSpy.count(); ++index)
    {
        finishedIds.append(finishedSpy.at(index).at(0).toString());
    }
    startedIds.sort();
    finishedIds.sort();
    QCOMPARE(startedIds, finishedIds);

    // 回填顺序 = 请求顺序（03 §3.5 第 4 条 / §7.5）
    const QList<axon::ChatRequest> requests = rig.provider().sentRequests();
    QCOMPARE(2, requests.size());
    QStringList toolCallIds;
    for (const axon::ChatMessage &message : requests.at(1).messages)
    {
        if (axon::MessageRole::Tool == message.role)
        {
            toolCallIds.append(message.toolCallId);
        }
    }
    QCOMPARE(3, toolCallIds.size());
    QCOMPARE(QString("call_a"), toolCallIds.at(0));
    QCOMPARE(QString("call_b"), toolCallIds.at(1));
    QCOMPARE(QString("call_c"), toolCallIds.at(2));

    cancelAndWait(pRequest);
}

void TestApproval::t25_cancelAll_marksToolCancelled()
{
    FakeTool tool(QString("slow_tool"));
    tool.setMode(FakeTool::Mode::BlockUntilCancelled);
    tool.setBlockTimeoutMs(10000);  // 远大于用例等待上限，真正终止靠取消

    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_slow"), tool.name(), QString("{}")));

    axon::Request *pRequest = rig.session()->send(QString("跑一个慢工具"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy finishedSpy(pRequest, &axon::Request::toolCallFinished);
    QSignalSpy cancelledSpy(pRequest, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(startedSpy.count(), 1, 5000);

    // Session::cancelAll 走 Request::cancel()，取消是异步的（Session.h）
    QElapsedTimer timer;
    timer.start();
    rig.session()->cancelAll();

    QTRY_COMPARE_WITH_TIMEOUT(finishedSpy.count(), 1, 5000);
    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(finishedSpy.at(0).at(2));
    QCOMPARE(axon::ErrorCode::ToolCancelled, error.code);
    QVERIFY2(true == tool.cancellationObserved(), "工具必须观察到协作式取消标志（03 §7.6）");
    QVERIFY2(timer.elapsed() < 5000, "取消必须在有界时间内生效（03 §7.6：100 ms 级响应）");

    // 整轮取消不追加 tool 消息（03 §7.6）
    const QList<axon::ChatMessage> messages = rig.session()->messages();
    for (const axon::ChatMessage &message : messages)
    {
        QVERIFY2(axon::MessageRole::Tool != message.role, "取消整轮请求时不得回填 tool 消息（A7）");
    }
}

void TestApproval::t27_emptyApiKey_failsBeforeRequest()
{
    axon::Config config = makeConfig();
    config.provider.setApiKey(QString());  // 首启无密钥：validate() 不拦，首次请求前本地失败（R-3）

    TestRig rig(config);
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));

    scriptTextRound(&rig.provider(), QString("不应到达这里"));
    axon::Request *pRequest = rig.session()->send(QString("你好"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy failedSpy(pRequest, &axon::Request::failed);
    QSignalSpy finishedSpy(pRequest, &axon::Request::finished);

    QTRY_COMPARE_WITH_TIMEOUT(failedSpy.count(), 1, 5000);

    const axon::Error error = qvariant_cast<axon::Error>(failedSpy.at(0).at(0));
    QCOMPARE(axon::ErrorCode::ConfigMissingApiKey, error.code);
    QVERIFY2(false == error.message.isEmpty(), "错误消息必须可直接展示（Error.h）");
    QVERIFY2(0 == rig.provider().sendChatCount(), "空密钥必须在本地拦截，不得发起请求（R-3）");
    QCOMPARE(0, finishedSpy.count());
}

void TestApproval::t30_unregisterWhileBusy_noCrash()
{
    FakeTool tool(QString("slow_tool"));
    tool.setMode(FakeTool::Mode::BlockUntilCancelled);
    tool.setBlockTimeoutMs(10000);

    TestRig rig(makeConfig());
    QVERIFY2(nullptr != rig.client(), qPrintable(rig.error().message));
    QVERIFY(true == registerAndEnable(rig.client(), &tool));

    scriptToolRound(&rig.provider(), QList<axon::ToolCall>()
        << makeCall(QString("call_busy"), tool.name(), QString("{}")));

    axon::Request *pRequest = rig.session()->send(QString("在途调用时注销"));
    QVERIFY(nullptr != pRequest);

    QSignalSpy startedSpy(pRequest, &axon::Request::toolCallStarted);
    QSignalSpy cancelledSpy(pRequest, &axon::Request::cancelled);

    QTRY_COMPARE_WITH_TIMEOUT(startedSpy.count(), 1, 5000);
    QVERIFY2(true == rig.client()->isToolBusy(tool.name()), "在途调用期间 isToolBusy 必须为 true");

    // 03 §3.4：注销不等待在途调用；宿主须自行保证对象寿命（本用例让工具活到用例结束）
    axon::Error unregisterError;
    QVERIFY2(true == rig.client()->unregisterTool(tool.name(), &unregisterError),
             qPrintable(unregisterError.message));
    QVERIFY2(false == toolNames(rig.client()->availableTools()).contains(tool.name()),
             "注销后不得再出现在 availableTools()");
    // Client.h：注销后按"未注册"处理 → isToolBusy 返回 false；在途调用仍在后台收口（不崩溃即可）
    QVERIFY2(false == rig.client()->isToolBusy(tool.name()),
             "注销后 isToolBusy 按未注册处理返回 false（Axon/Client.h）");

    // 收尾：取消在途调用；工具对象在栈上活到最后，不出现悬空指针（不崩溃即通过）
    pRequest->cancel();
    QTRY_COMPARE_WITH_TIMEOUT(cancelledSpy.count(), 1, 5000);
    QVERIFY2(true == tool.cancellationObserved(), "在途调用必须收到取消标志（注销不影响取消传播）");
}

void TestApproval::t33_osInfo_metadataAndResultFields()
{
    axon::ToolsConfig::OsInfo config;  // 默认 includeHostName=false
    axon::OsInfoTool tool(config);

    // 名称/描述/参数 Schema（03 §2.1：无参工具也必须给 {"type":"object","properties":{}}）
    QCOMPARE(QString("os_info"), tool.name());
    QVERIFY2(false == tool.description().isEmpty(), "os_info 必须有一句话说明（给模型看）");
    const QJsonObject schema = tool.parametersSchema();
    QCOMPARE(QString("object"), schema.value(QString("type")).toString());
    QVERIFY2(true == schema.contains(QString("properties")), "无参工具也不得省略 properties（R-1/03 §3.5）");
    QCOMPARE(0, schema.value(QString("required")).toArray().size());

    axon::ToolResult result;
    axon::Error error;
    axon::ToolContext context;  // 测试内直接构造：公开构造仅供库内部使用（Tool.h）
    QVERIFY2(true == tool.execute(QJsonObject(), context, &result, &error), qPrintable(error.message));
    QCOMPARE(axon::ErrorCode::NoError, error.code);
    QVERIFY2(false == result.text.isEmpty(), "os_info 必须返回可读文本（供模型理解宿主环境）");

    // 结果字段契约（03 §2.1 + 阶段 3 评审 M-03）：meta 至少带 os / version / arch
    QVERIFY2(true == result.meta.contains(QString("os")), "meta.os 必须存在");
    QVERIFY2(true == result.meta.contains(QString("version")), "meta.version 必须存在");
    QVERIFY2(true == result.meta.contains(QString("arch")), "meta.arch 必须存在");
    QVERIFY2(false == result.meta.value(QString("os")).toString().isEmpty(), "meta.os 不得为空");
    QVERIFY2(false == result.meta.value(QString("arch")).toString().isEmpty(), "meta.arch 不得为空");

    // 默认不返回主机名（可识别信息，03 §2.1：includeHostName 默认 false）
    QVERIFY2(false == result.meta.contains(QString("hostName")), "默认不得返回主机名");
}

QTEST_GUILESS_MAIN(TestApproval)

#include "tst_approval.moc"
