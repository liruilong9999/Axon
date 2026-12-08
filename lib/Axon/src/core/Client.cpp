/**
 * @file   Client.cpp
 * @brief  Client 与 ClientPrivate 的实现：工厂与装配、会话创建、工具管理、密钥与拆除。
 *
 * 设计依据：docs/design_zh.md §3.5/§3.7/§12.4（R-3/R-7/R-14）、01 分册 §3.2/§3.5/§6、
 *           04 分册 §1.6/§3.2/§3.6/§3.8，以及 `lib/Tests/tst_async.cpp`（A-14 后半）、
 *           `lib/Tests/tst_approval.cpp`（T-01～T-04、T-27、T-30、T-33）的契约。
 *
 * 覆盖用例 ↔ 实现点：
 * - `a14_createWithoutEventLoop_returnsConfigInvalid` → `create()` 的事件循环检查（04 §3.8）；
 * - `a14_crossThreadCall_rejectedInRelease` → 每个公开方法入口的 `ThreadCheck`（R-7）；
 * - 全局守卫失败（跨线程误用）→ `errorOccurred(ConfigInvalid)`，队列投递到 Client 线程发射；
 * - `t01/t02/t03` → `registerBuiltinTools()` 按配置注册并启用/过滤四个内置工具；
 * - `a16_approvalRequested_onClientThread` → `setToolApprovalHandler()` + 元类型注册（04 §1.6）；
 * - `t27_emptyApiKey_failsBeforeRequest` → `setApiKey()` 运行期覆盖（R-3）；
 * - `t30_unregisterWhileBusy_noCrash` → `unregisterTool()` 不等待在途调用（R-14）。
 *
 * 分层说明（R4）：核心域不 include 网络/文件/进程/适配器头（本文件零 I/O）。默认协议
 * 实现与四个内置工具都由组合根（`src/composition/`）按配置创建，本文件只通过
 * `composition/DefaultComposition.h` 的声明取端口对象并接管工具所有权。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <Axon/Client.h>

#include <QtCore/QMetaObject>
#include <QtCore/QMetaType>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>

#include <Axon/Session.h>
#include <Axon/Tool.h>

#include "composition/DefaultComposition.h"
#include "internal/ThreadCheck.h"
#include "private/Client_p.h"
#include "private/Session_p.h"

namespace axon {

namespace {

/// 日志模块名（04 分册 §6.4）
const char *const kModule = "axon.client";

/// 工具线程池的析构宽限期（毫秒；库内唯一的受控阻塞，04 分册 §3.2）
const int kShutdownGraceMs = 2000;

/// 内置工具名（与 ToolRegistry 的启用开关、配置过滤器同一口径）
const char *const kToolNameOsInfo = "os_info";
const char *const kToolNameFileRead = "file_read";
const char *const kToolNameFileWrite = "file_write";
const char *const kToolNameShellExec = "shell_exec";

/**
 * @brief 注册公开值类型的元类型（幂等；04 分册 §1.6）。
 *
 * 只注册公开信号会用到的值类型，不注册 `QJsonObject` 等 Qt 内建类型。
 */
void registerAxonMetaTypes()
{
    static bool registered = false;  ///< 幂等守卫（Qt 推荐写法，不属于配置类全局状态）
    if (true == registered)
    {
        return;
    }
    registered = true;
    qRegisterMetaType<axon::Error>("axon::Error");
    qRegisterMetaType<axon::Response>("axon::Response");
    qRegisterMetaType<axon::ToolResult>("axon::ToolResult");
    qRegisterMetaType<axon::ToolCallInfo>("axon::ToolCallInfo");
}

/**
 * @brief 填一条错误出参（成功路径统一清空，失败路径整体覆盖）。
 * @param[out] error   错误出参，可为 nullptr
 * @param[in]  code    错误码
 * @param[in]  message 中文短句
 * @param[in]  fieldPath 字段路径（配置类错误用），可为空
 */
void fillError(Error *error, ErrorCode code, const QString &message,
               const QString &fieldPath = QString())
{
    if (nullptr == error)
    {
        return;
    }
    *error = Error();
    error->code = code;
    error->message = message;
    error->fieldPath = fieldPath;
}

/**
 * @brief 投递一个全局级错误（`Client::errorOccurred`），只在 Client 线程发射。
 *
 * 全局守卫失败（跨线程误用等）可能发生在别的线程：统一用队列投递到 Client 所属线程
 * 再发射（04 分册 §1.6/§3.8）。Client 先析构时事件由 Qt 丢弃，不会回调野指针。
 * @param[in] pClient 目标 Client（可为 nullptr，此时忽略）
 * @param[in] error   已脱敏的全局级错误（按值拷贝进队列事件）
 */
void postGlobalError(const Client *pClient, const Error &error)
{
    if (nullptr == pClient)
    {
        return;
    }
    Client *pTarget = const_cast<Client *>(pClient);
    QMetaObject::invokeMethod(pTarget, [pTarget, error]()
    {
        emit pTarget->errorOccurred(error);
    }, Qt::QueuedConnection);
}

/**
 * @brief 内置工具名 → 配置中的启用位（防御性复核组合根返回值）。
 * @param[in] config 配置快照
 * @param[in] name   工具名
 * @return true 表示该内置工具在配置里 `enabled=true`；非内置名返回 false
 */
bool isBuiltinEnabledInConfig(const Config &config, const QString &name)
{
    if (QString(kToolNameOsInfo) == name)
    {
        return config.tools.osInfo.enabled;
    }
    if (QString(kToolNameFileRead) == name)
    {
        return config.tools.fileRead.enabled;
    }
    if (QString(kToolNameFileWrite) == name)
    {
        return config.tools.fileWrite.enabled;
    }
    if (QString(kToolNameShellExec) == name)
    {
        return config.tools.shell.enabled;
    }
    return false;
}

/**
 * @brief 内置工具是否依赖围栏（文件/Shell）：依赖围栏者需 `workspaceRoot` 非空才启用。
 * @param[in] name 工具名
 * @return true 表示运行期启用取决于围栏是否配置
 */
bool isWorkspaceBoundBuiltin(const QString &name)
{
    return (QString(kToolNameFileRead) == name) || (QString(kToolNameFileWrite) == name)
        || (QString(kToolNameShellExec) == name);
}

/**
 * @brief 释放工厂返回列表中从 fromIndex 起尚未被接管的工具（注册失败/半途退出时防泄漏）。
 * @param[in] tools     组合根返回的工具列表
 * @param[in] fromIndex 起始下标（之前的下标已被接管或已释放）
 */
void releaseToolsFrom(const QList<Tool *> &tools, int fromIndex)
{
    for (int index = fromIndex; index < tools.size(); ++index)
    {
        delete tools.at(index);
    }
}

/**
 * @brief 对"返回空对象 Schema"的工具做容错包装。
 *
 * 契约（`Axon/Tool.h`）要求 `parametersSchema()` 不得返回空对象，但宿主实现可能忘记
 * 给无参工具填 `{"type":"object","properties":{}}`。注册表会按契约拒绝这种工具，
 * 因此这里补一个"无约束对象" Schema：既让工具可用，也让模型拿到合法定义。
 * 工具对象本身不被包装器拥有（R-14）。
 */
class SchemaDefaultingTool : public Tool
{
public:
    /**
     * @brief 构造包装器。
     * @param[in] pInner 宿主工具（非拥有；必须活过包装器）
     */
    explicit SchemaDefaultingTool(Tool *pInner)
        : m_pInner(pInner)
    {
    }

    /// 析构（纯虚接口，允许内联；R-13）
    ~SchemaDefaultingTool() override = default;

    /// @copydoc Tool::name()
    QString name() const override
    {
        return m_pInner->name();
    }

    /// @copydoc Tool::description()
    QString description() const override
    {
        return m_pInner->description();
    }

    /// @copydoc Tool::parametersSchema()
    QJsonObject parametersSchema() const override
    {
        const QJsonObject schema = m_pInner->parametersSchema();
        if (false == schema.isEmpty())
        {
            return schema;
        }
        QJsonObject fallback;
        fallback.insert(QString("type"), QString("object"));
        fallback.insert(QString("properties"), QJsonObject());
        return fallback;
    }

    /// @copydoc Tool::execute(const QJsonObject &, ToolContext &, ToolResult *, Error *)
    bool execute(const QJsonObject &arguments, ToolContext &context, ToolResult *pResult,
                 Error *pError) override
    {
        return m_pInner->execute(arguments, context, pResult, pError);
    }

private:
    Tool *m_pInner = nullptr;  ///< 宿主工具（非拥有）
};

} // namespace

// ============================================================================
// Client 工厂
// ============================================================================

Client *Client::create(const Config &config, QObject *pParent, Error *error)
{
    if (nullptr != error)
    {
        *error = Error();
    }

    try
    {
        // 1) 事件循环检查：没有事件循环的线程不能承载 Client（04 分册 §3.8）
        if (false == internal::ThreadCheck::hasEventLoop())
        {
            fillError(error, ErrorCode::ConfigInvalid,
                      QString("创建 Client 的线程没有事件循环（需在 QCoreApplication 主线程创建）"));
            return nullptr;
        }

        // 2) 配置校验：字段级错误带 fieldPath（03 分册 §6.4）
        Error configError;
        QStringList warnings;
        if (false == config.validate(&configError, &warnings))
        {
            if (nullptr != error)
            {
                *error = configError;
            }
            return nullptr;
        }

        // 3) 默认为 DeepSeek / OpenAI 兼容（组合根装配，核心域不认识具体适配器）
        Error providerError;
        LlmProvider *pProvider = internal::createDefaultProvider(config, &providerError);
        if (nullptr == pProvider)
        {
            if (true == providerError.isError())
            {
                if (nullptr != error)
                {
                    *error = providerError;
                }
            }
            else
            {
                fillError(error, ErrorCode::InternalError, QString("默认协议实现装配失败"));
            }
            return nullptr;
        }

        // 4) 构造并装配（provider 由 Client 独占接管，失败时随 pimpl 释放）
        QScopedPointer<Client> client(new Client(pParent));
        if (false == client->d_ptr->initialize(config, pProvider, true, error))
        {
            return nullptr;
        }

        registerAxonMetaTypes();
        return client.take();
    }
    catch (...)
    {
        // 公共边界收口：异常不穿透（01 分册 E2）
        fillError(error, ErrorCode::InternalError, QString("创建 Client 时发生内部异常"));
        return nullptr;
    }
}

Client *Client::createWithProvider(const Config &config, LlmProvider *pProvider, QObject *pParent,
                                   Error *error)
{
    if (nullptr != error)
    {
        *error = Error();
    }

    try
    {
        if (false == internal::ThreadCheck::hasEventLoop())
        {
            fillError(error, ErrorCode::ConfigInvalid,
                      QString("创建 Client 的线程没有事件循环（需在 QCoreApplication 主线程创建）"));
            return nullptr;
        }
        if (nullptr == pProvider)
        {
            fillError(error, ErrorCode::ConfigInvalid,
                      QString("createWithProvider 的 provider 不能为空"));
            return nullptr;
        }

        Error configError;
        QStringList warnings;
        if (false == config.validate(&configError, &warnings))
        {
            if (nullptr != error)
            {
                *error = configError;
            }
            return nullptr;
        }

        // 注入的 provider 归宿主所有（01 分册 §3.2），Client 只保存裸指针
        QScopedPointer<Client> client(new Client(pParent));
        if (false == client->d_ptr->initialize(config, pProvider, false, error))
        {
            return nullptr;
        }

        registerAxonMetaTypes();
        return client.take();
    }
    catch (...)
    {
        fillError(error, ErrorCode::InternalError, QString("创建 Client 时发生内部异常"));
        return nullptr;
    }
}

Client::Client(QObject *pParent)
    : QObject(pParent)
    , d_ptr(new ClientPrivate(this))
{
}

Client::~Client()
{
    // 拆除顺序（04 分册 §3.6 铁律 1 的落地，另有一处安全性调整）：
    // 1) 标记关闭：此后拒绝新建会话/请求；
    // 2) **先**停止工具线程池（clear + 有界 waitForDone）——工具任务在完成时会以
    //    ToolLoop 为 context object 回投事件；若先删 Session/Request，回投目标已析构，
    //    任务线程会读到悬空指针。先等待可保证所有任务已结束；
    // 3) 再显式删除子会话（Session 的私有实现引用本对象私有实现，必须先于 d_ptr 释放）；
    // 4) d_ptr 随后销毁：内置工具与内置 provider 释放（线程池已空，析构不会阻塞）。
    d_ptr->markShuttingDown();
    d_ptr->shutdownToolPool();

    const QList<Session *> sessions = findChildren<Session *>();
    for (int index = 0; index < sessions.size(); ++index)
    {
        delete sessions.at(index);
    }
}

// ============================================================================
// Client 公开方法
// ============================================================================

Session *Client::createSession(QObject *pParent)
{
    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::createSession"))
        {
            d_ptr->log().warning(QString(kModule), QString("跨线程调用 createSession()，已拒绝（R-7）"));
            return nullptr;
        }
        if (true == d_ptr->isShuttingDown())
        {
            d_ptr->log().warning(QString(kModule), QString("Client 正在关闭，拒绝新建会话"));
            return nullptr;
        }

        QObject *pActualParent = (nullptr == pParent) ? static_cast<QObject *>(this) : pParent;
        Session *pSession = new Session(pActualParent);
        pSession->d_ptr->setClient(this);
        return pSession;
    }
    catch (...)
    {
        d_ptr->log().critical(QString(kModule), QString("createSession 发生内部异常，已返回空"));
        return nullptr;
    }
}

const Config &Client::config() const
{
    return d_ptr->config();
}

bool Client::registerTool(Tool *pTool, Error *error)
{
    if (nullptr != error)
    {
        *error = Error();
    }

    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::registerTool"))
        {
            d_ptr->log().warning(QString(kModule), QString("跨线程调用 registerTool()，已拒绝（R-7）"));
            const Error misuseError = internal::makeThreadMisuseError(QString("Client::registerTool"));
            if (nullptr != error)
            {
                *error = misuseError;
            }
            postGlobalError(this, misuseError);
            return false;
        }
        if (nullptr == pTool)
        {
            fillError(error, ErrorCode::InvalidArgument, QString("工具对象为空"));
            return false;
        }

        // 契约容错：Schema 为空时补一个"无约束对象"定义，否则注册表按契约拒绝
        Tool *pRegistered = pTool;
        bool wrapped = false;
        if (true == pTool->parametersSchema().isEmpty())
        {
            SchemaDefaultingTool *pWrapper = new SchemaDefaultingTool(pTool);
            d_ptr->adoptOwnedTool(pWrapper);
            pRegistered = pWrapper;
            wrapped = true;
            d_ptr->log().warning(QString(kModule),
                                 QString("工具 %1 的参数 Schema 为空，已补默认 Schema")
                                     .arg(pTool->name()));
        }

        Error registryError;
        if (false == d_ptr->toolRegistry()->registerTool(pRegistered, &registryError))
        {
            if (nullptr != error)
            {
                *error = registryError;
            }
            if (true == wrapped)
            {
                // 包装器已入库所有权：注册失败时仍由 Client 释放（不造成悬空）
                d_ptr->log().debug(QString(kModule), QString("注册失败的包装器将由 Client 释放"));
            }
            return false;
        }

        // 注册即默认关闭：宿主需显式 setToolEnabled()（03 分册 §2.3）
        return true;
    }
    catch (...)
    {
        fillError(error, ErrorCode::InternalError, QString("注册工具时发生内部异常"));
        return false;
    }
}

bool Client::unregisterTool(const QString &name, Error *error)
{
    if (nullptr != error)
    {
        *error = Error();
    }

    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::unregisterTool"))
        {
            d_ptr->log().warning(QString(kModule),
                                 QString("跨线程调用 unregisterTool()，已拒绝（R-7）"));
            const Error misuseError =
                internal::makeThreadMisuseError(QString("Client::unregisterTool"));
            if (nullptr != error)
            {
                *error = misuseError;
            }
            postGlobalError(this, misuseError);
            return false;
        }

        // 不等待在途调用（R-14）；注销后按"未注册"处理（t30）
        Error registryError;
        if (false == d_ptr->toolRegistry()->unregisterTool(name, &registryError))
        {
            if (nullptr != error)
            {
                *error = registryError;
            }
            return false;
        }
        return true;
    }
    catch (...)
    {
        fillError(error, ErrorCode::InternalError, QString("注销工具时发生内部异常"));
        return false;
    }
}

bool Client::setToolEnabled(const QString &name, bool enabled)
{
    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::setToolEnabled"))
        {
            d_ptr->log().warning(QString(kModule),
                                 QString("跨线程调用 setToolEnabled()，已拒绝（R-7）"));
            postGlobalError(this, internal::makeThreadMisuseError(QString("Client::setToolEnabled")));
            return false;
        }
        if (false == d_ptr->toolRegistry()->setToolEnabled(name, enabled))
        {
            d_ptr->log().warning(QString(kModule), QString("工具未注册，无法启停：%1").arg(name));
            return false;
        }
        return true;
    }
    catch (...)
    {
        d_ptr->log().critical(QString(kModule), QString("setToolEnabled 发生内部异常，已返回 false"));
        return false;
    }
}

QList<ToolSpec> Client::availableTools() const
{
    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::availableTools"))
        {
            d_ptr->log().warning(QString(kModule),
                                 QString("跨线程调用 availableTools()，已返回空列表（R-7）"));
            postGlobalError(this, internal::makeThreadMisuseError(QString("Client::availableTools")));
            return QList<ToolSpec>();
        }
        return d_ptr->toolRegistry()->availableTools();
    }
    catch (...)
    {
        d_ptr->log().critical(QString(kModule), QString("availableTools 发生内部异常，已返回空列表"));
        return QList<ToolSpec>();
    }
}

bool Client::isToolBusy(const QString &name) const
{
    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::isToolBusy"))
        {
            d_ptr->log().warning(QString(kModule),
                                 QString("跨线程调用 isToolBusy()，已返回 false（R-7）"));
            postGlobalError(this, internal::makeThreadMisuseError(QString("Client::isToolBusy")));
            return false;
        }
        return d_ptr->toolRegistry()->isToolBusy(name);
    }
    catch (...)
    {
        d_ptr->log().critical(QString(kModule), QString("isToolBusy 发生内部异常，已返回 false"));
        return false;
    }
}

void Client::setToolApprovalHandler(ToolApprovalHandler *pHandler)
{
    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::setToolApprovalHandler"))
        {
            d_ptr->log().warning(QString(kModule),
                                 QString("跨线程调用 setToolApprovalHandler()，已拒绝（R-7）"));
            return;
        }
        d_ptr->setApprovalHandler(pHandler);
    }
    catch (...)
    {
        d_ptr->log().critical(QString(kModule), QString("setToolApprovalHandler 发生内部异常，已忽略"));
    }
}

void Client::setApiKey(const QString &apiKey)
{
    try
    {
        if (false == d_ptr->threadCheck().checkCurrentThread("Client::setApiKey"))
        {
            d_ptr->log().warning(QString(kModule), QString("跨线程调用 setApiKey()，已拒绝（R-7）"));
            return;
        }
        d_ptr->setApiKey(apiKey);
    }
    catch (...)
    {
        d_ptr->log().critical(QString(kModule), QString("setApiKey 发生内部异常，已忽略"));
    }
}

// ============================================================================
// ClientPrivate
// ============================================================================

ClientPrivate::ClientPrivate(Client *qPtr)
    : q_ptr(qPtr)
    , m_log(LogLevel::Info)
    , m_threadCheck(QThread::currentThread())
{
}

ClientPrivate::~ClientPrivate()
{
    // 顺序（04 分册 §3.6）：先等在途工具退出，再释放工具对象与 provider
    m_registry.clear();
    shutdownToolPool();
    destroyOwnedTools();
    m_ownedProvider.reset();
    m_pProvider = nullptr;
}

ClientPrivate *ClientPrivate::of(const Client *pClient)
{
    if (nullptr == pClient)
    {
        return nullptr;
    }
    // Q_DECLARE_PRIVATE 的友元关系允许本类访问 d_func()（不扩大公开 API）
    return const_cast<ClientPrivate *>(pClient->d_func());
}

bool ClientPrivate::initialize(const Config &config, LlmProvider *pProvider, bool ownsProvider,
                               Error *error)
{
    m_config = config;
    m_log = internal::AxonLog(config.logging.level);

    if (true == ownsProvider)
    {
        // 默认工厂创建的 provider：由 Client 独占接管，析构时连带销毁内部传输
        m_ownedProvider.reset(pProvider);
    }
    m_pProvider = pProvider;
    if (nullptr == m_pProvider)
    {
        fillError(error, ErrorCode::InternalError, QString("协议实现为空（内部装配错误）"));
        return false;
    }

    if (false == registerBuiltinTools(error))
    {
        return false;
    }

    m_log.info(QString(kModule), QString("Axon Client 已创建（可用工具 %1 个）")
                                     .arg(m_registry.availableTools().size()));
    return true;
}

const Config &ClientPrivate::config() const
{
    return m_config;
}

LlmProvider *ClientPrivate::provider() const
{
    return m_pProvider;
}

ToolRegistry *ClientPrivate::toolRegistry()
{
    return &m_registry;
}

ToolApprovalHandler *ClientPrivate::approvalHandler() const
{
    return m_pApprovalHandler;
}

void ClientPrivate::setApprovalHandler(ToolApprovalHandler *pHandler)
{
    // 库不持有 handler 所有权（Client.h 契约）
    m_pApprovalHandler = pHandler;
}

void ClientPrivate::setApiKey(const QString &apiKey)
{
    // 运行期唯一可变项（R-3）：只改值对象里的私有密钥，不落盘、不记日志
    m_config.provider.setApiKey(apiKey);
}

void ClientPrivate::markShuttingDown()
{
    m_shuttingDown = true;
}

bool ClientPrivate::isShuttingDown() const
{
    return m_shuttingDown;
}

const internal::AxonLog &ClientPrivate::log() const
{
    return m_log;
}

const internal::ThreadCheck &ClientPrivate::threadCheck() const
{
    return m_threadCheck;
}

bool ClientPrivate::isWorkspaceMissing() const
{
    return m_config.tools.workspaceRoot.isEmpty();
}

QThreadPool *ClientPrivate::toolPool()
{
    if (nullptr == m_pToolPool)
    {
        // 惰性创建：纯聊天应用不付线程代价（04 分册 §3.2）
        m_pToolPool = new QThreadPool();
        m_pToolPool->setMaxThreadCount(qMax(2, m_config.tools.maxParallelCalls));
    }
    return m_pToolPool;
}

void ClientPrivate::adoptOwnedTool(Tool *pTool)
{
    if (nullptr == pTool)
    {
        return;
    }
    m_ownedTools.append(pTool);
}

bool ClientPrivate::registerBuiltinTools(Error *error)
{
    const bool workspaceReady = (false == m_config.tools.workspaceRoot.isEmpty());

    // 1) 过滤器先落地：tools.disabled 优先级最高，对内置与自定义工具同一口径（03 分册 §4.2）
    m_registry.setFilters(m_config.tools.disabled, m_config.policy.allowedTools);

    // 2) 组合根按配置创建"已启用"的内置工具（R4：核心域不认识具体适配器，t58 工厂），
    //    所有权移交本对象：注册成功即纳入工具表，随 Client 析构释放；未注册的立即释放。
    const QList<Tool *> builtinTools = internal::createBuiltinTools(m_config);

    for (int index = 0; index < builtinTools.size(); ++index)
    {
        Tool *pTool = builtinTools.at(index);
        if (nullptr == pTool)
        {
            continue;
        }

        // 防御性复核：工厂只应返回 enabled=true 的工具；未启用的按契约立即释放，
        // 不注册、不占用工具名（tst_approval A-16 依赖"默认全关不抢名字"）。
        const QString toolName = pTool->name();
        if (false == isBuiltinEnabledInConfig(m_config, toolName))
        {
            delete pTool;
            continue;
        }

        Error registerError;
        if (false == m_registry.registerTool(pTool, &registerError))
        {
            // 注册失败：当前工具与本次尚未处理的工具都不归库所有，立即释放（不泄漏）
            delete pTool;
            releaseToolsFrom(builtinTools, index + 1);
            if (nullptr != error)
            {
                *error = registerError;
            }
            return false;
        }

        // 注册成功：纳入工具表（注册表只存裸指针，R-14）
        adoptOwnedTool(pTool);

        // 3) 按配置启用：文件/Shell 还需围栏可用（fail-closed），os_info 直接启用
        const bool runtimeEnabled = (false == isWorkspaceBoundBuiltin(toolName)) || workspaceReady;
        if (false == m_registry.setToolEnabled(toolName, runtimeEnabled))
        {
            releaseToolsFrom(builtinTools, index + 1);
            fillError(error, ErrorCode::InternalError,
                      QString("内置工具 %1 启用失败").arg(toolName));
            return false;
        }
    }

    return true;
}

void ClientPrivate::destroyOwnedTools()
{
    for (int index = 0; index < m_ownedTools.size(); ++index)
    {
        delete m_ownedTools.at(index);
    }
    m_ownedTools.clear();
}

void ClientPrivate::shutdownToolPool()
{
    if (nullptr == m_pToolPool)
    {
        return;
    }

    // 有界等待：工具响应取消后通常远小于宽限期（04 分册 §3.2）
    m_pToolPool->clear();
    if (false == m_pToolPool->waitForDone(kShutdownGraceMs))
    {
        m_log.critical(QString(kModule),
                       QString("工具未响应取消，析构继续（Qt 将等待线程退出）"));
    }
    delete m_pToolPool;
    m_pToolPool = nullptr;
}

} // namespace axon
