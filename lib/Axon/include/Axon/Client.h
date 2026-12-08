/**
 * @file   Client.h
 * @brief  Axon 客户端门面：配置注入、会话创建、工具管理与全局错误出口。
 *
 * 设计依据：docs/design_zh.md §3.5/§3.6/§3.7、04 分册、AGENTS.md。
 * 阶段 2 仅提供接口骨架（声明 + pimpl 指针），功能实现留阶段 4。
 *
 * 公开头约束：只 include QtCore；不出现网络/进程/线程等实现细节类型。
 */
#ifndef AXON_CLIENT_H
#define AXON_CLIENT_H

#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>

#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/Export.h>
#include <Axon/Types.h>

namespace axon {

class ClientPrivate;        ///< 私有实现（impl），定义在 src/core/private/Client_p.h
class LlmProvider;          ///< 协议端口（LlmProvider.h）：仅注入自定义后端时使用
class Session;              ///< 会话对象（Session.h）
class Tool;                 ///< 工具端口（Tool.h）：宿主实现后注册到 Client
class ToolApprovalHandler;  ///< 宿主确认通道（Tool.h）：危险工具执行前的异步确认

/*!
 * @brief Axon 客户端：库的组合根（composition root）与全局错误出口。
 *
 * 线程亲和（thread affinity）：本对象属于创建它的线程（下称 Client 线程），
 * 该线程必须有事件循环；创建后不支持 moveToThread（L1）。Client 与 Session/
 * Request、工具注册/开关、setApiKey、setToolApprovalHandler 等公开方法都只能在
 * Client 线程调用；跨线程请用 QMetaObject::invokeMethod 回投，库不会静默排队。
 * Debug 构建对线程误用做断言，Release 构建返回失败/空并记中文 warning。
 *
 * 所有权（ownership）：
 * - 内置 provider、transport、工具线程池与工具注册表由 pimpl（私有实现）拥有；
 * - 注册的 Tool 与 createWithProvider 注入的 LlmProvider 归宿主所有，
 *   宿主必须保证它们活过 Client（且自定义 provider 必须与 Client 同线程）；
 * - parent 为空时由调用方负责 delete Client。
 *
 * 释放：销毁 Client 会取消其下所有在途 Request（析构路径静默取消，不再发射业务
 * 信号），并释放内置适配器；必须在 QCoreApplication 退出前完成。不要在信号槽里
 * 直接 delete Client，应使用 deleteLater 或应用退出流程统一销毁。
 *
 * 工具默认状态：所有内置工具默认关闭，需调用 setToolEnabled() 显式启用；
 * 围栏（workspaceRoot）为空时文件/Shell 工具不可用（fail-closed，见 03 分册）。
 */
class AXON_EXPORT Client : public QObject
{
    Q_OBJECT
    Q_DECLARE_PRIVATE(Client)
    Q_DISABLE_COPY(Client)

public:
    /*!
     * @brief 创建客户端：校验配置、装配默认 provider（默认 DeepSeek/OpenAI 兼容）。
     * @param[in]  config 配置值对象；由 example 读取文件/环境变量后注入，库不读文件。
     * @param[in]  parent QObject 父对象；为空表示由调用方负责释放。
     * @param[out] error  失败原因出参，可为 nullptr；调用方无需预初始化，
     *                    失败时由库整体填充（不保留旧值）。
     * @return 成功返回新建 Client；失败返回 nullptr 并填 error
     *         （配置校验类错误：ConfigInvalid/ConfigInvalidValue/ConfigMissingKey/
     *         ConfigUnknownProvider 等，全集见 ErrorCode）。
     * @note 必须在 Client 线程调用，且该线程必须有事件循环；否则返回 nullptr +
     *       ConfigInvalid。Debug 构建会对线程误用做断言。
     * @note 创建阶段不发起网络请求、也不校验 API Key 是否为空：空密钥在首次请求前
     *       才本地失败为 ConfigMissingApiKey（R-3，不发起网络请求）；网络类错误
     *       （NetworkError/Timeout 等）属于请求/运行期，不由本工厂返回。
     * @see createWithProvider、AGENTS.md §9 关键不变量
     */
    static Client *create(const Config &config, QObject *parent = nullptr,
                          Error *error = nullptr);

    /*!
     * @brief 注入自定义协议实现（自定义后端或测试替身）。
     * @param[in]  config   配置值对象（与 create 相同的校验规则）。
     * @param[in]  provider 自定义 LlmProvider，所有权归调用方，生命周期必须长于 Client；
     *                     且必须与 Client 同线程创建与使用（thread affinity，见 02 分册）。
     * @param[in]  parent   QObject 父对象；为空表示由调用方负责释放。
     * @param[out] error    失败原因出参，可为 nullptr。
     * @return 成功返回新建 Client；失败返回 nullptr 并填 error（错误码同 create）。
     * @note 命名区分于 create(config, parent, error)，避免 nullptr 实参造成重载歧义
     *       （R-14/MIN-04）；内部同样完成元类型注册与事件循环检查。
     */
    static Client *createWithProvider(const Config &config, LlmProvider *provider,
                                      QObject *parent = nullptr, Error *error = nullptr);

    /*!
     * @brief 析构客户端：取消在途请求、释放内置 provider/transport/工具线程池。
     * @note pimpl 析构在 .cpp 定义（QScopedPointer 需要完整类型，R-13）；
     *       工具线程池采用有界等待（上限固定、超时记 critical 日志）。
     *       不要在信号槽中直接 delete，使用 deleteLater 或退出流程统一销毁。
     */
    ~Client() override;

    /*!
     * @brief 创建一个会话。
     * @param[in] parent 会话的父对象；为 nullptr 时默认父对象为 this（随 Client 释放）。
     * @return 新会话指针（归 Client 所有）；线程误用或 Client 正在析构（关闭中）时返回 nullptr。
     * @note 仅可在 Client 线程调用。Client 被 delete（或随父对象析构）后即不可用：
     *       指针失效，再调用任何方法都是未定义行为，不能靠返回值判断"已关闭"。
     */
    Session *createSession(QObject *parent = nullptr);

    /*!
     * @brief 当前生效的配置快照（只读）。
     * @return 配置值对象引用；生命周期与 Client 相同，调用方不得长期持有该引用。
     */
    const Config &config() const;

    // ------------------------------------------------------------------
    // 工具管理（不接管 Tool 所有权；所有方法仅可在 Client 线程调用，R-7）
    // ------------------------------------------------------------------

    /*!
     * @brief 注册工具（库只保存裸指针，不接管所有权）。
     * @param[in]  tool  工具实现指针，非空；必须活过注销与所有在途调用。
     * @param[out] error 失败原因出参，可为 nullptr（重名、非法名、线程误用等）。
     * @return true 成功；false 失败并填 error（ToolAlreadyRegistered/ToolInvalidName 等）。
     * @note 注册不等于启用：默认关闭，需再调用 setToolEnabled()。
     */
    bool registerTool(Tool *tool, Error *error = nullptr);

    /*!
     * @brief 注销工具（不等待在途调用；调用方须保证工具对象活到所有调用结束）。
     * @param[in]  name  工具名。
     * @param[out] error 失败原因出参，可为 nullptr（未注册、线程误用等）。
     * @return true 成功；false 失败并填 error。
     */
    bool unregisterTool(const QString &name, Error *error = nullptr);

    /*!
     * @brief 启用/禁用已注册工具（默认全部关闭；禁用不会注销）。
     * @param[in] name    工具名。
     * @param[in] enabled true 启用；false 禁用。
     * @return true 成功；false 失败（未注册、线程误用等，记 warning）。
     */
    bool setToolEnabled(const QString &name, bool enabled);

    /*!
     * @brief 列出当前可用的工具定义（值拷贝，便于宿主做配置界面）。
     * @return 当前可用（已注册 + 已启用 + 未被配置排除）的工具定义列表，即将
     *         暴露给模型的集合；线程误用或该集合为空时返回空列表。
     * @note 口径同 03 分册 §4.2（tools.disabled / policy.allowedTools）；
     *       不返回已注销或已禁用项，也不返回未注册项。
     */
    QList<ToolSpec> availableTools() const;

    /*!
     * @brief 查询某工具是否有在途执行（注销前必须为 false）。
     * @param[in] name 工具名。
     * @return true 有在途调用；false 无（工具未注册时也返回 false）。
     */
    bool isToolBusy(const QString &name) const;

    // ------------------------------------------------------------------
    // 安全与密钥（仅可在 Client 线程调用）
    // ------------------------------------------------------------------

    /*!
     * @brief 设置宿主确认通道（危险工具调用前的异步确认）。
     * @param[in] handler 宿主实现的确认器，非空；库不持有所有权，
     *                    handler 必须长于 Client。
     * @note 未注册 handler 时，任何“需确认”的调用一律按拒绝处理（fail-closed）；
     *       确认应答对象 ToolApprovalReply 由库创建并持有，handler 不得 delete。
     * @see ToolApprovalHandler
     */
    void setToolApprovalHandler(ToolApprovalHandler *handler);

    /*!
     * @brief 运行期覆盖 API Key（首启无密钥、用户填写后继续、密钥轮换场景）。
     * @param[in] apiKey 新密钥；空串表示清除（下一次请求前以 ConfigMissingApiKey
     *                   本地失败，不发起网络请求）。
     * @note 密钥不落盘、不回显、不写日志；仅可在 Client 线程调用。
     */
    void setApiKey(const QString &apiKey);

signals:
    /*!
     * @brief 全局级错误（例如运行期 provider 不可用、默认配置被运行期改坏）。
     * @param[in] error 错误值对象（已脱敏）；值类型、不转移所有权。
     * @note 请求级错误一律走 Request::failed，不使用本信号（01 E4）。
     *       在 Client 线程发射；次数 0..N（不是终态信号）。
     */
    void errorOccurred(const axon::Error &error);

private:
    /*!
     * @brief 私有构造：只允许通过 create/createWithProvider 创建。
     * @param[in] parent QObject 父对象。
     */
    explicit Client(QObject *parent);

    QScopedPointer<ClientPrivate> d_ptr;  ///< 私有实现指针（独占所有权，pimpl）
};

} // namespace axon

#endif // AXON_CLIENT_H
