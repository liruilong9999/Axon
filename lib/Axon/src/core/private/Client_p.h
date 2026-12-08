/**
 * @file   Client_p.h
 * @brief  Client 的私有实现（impl）：配置快照、provider、工具注册表、线程池与拆除顺序。
 *
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 * 命名遵循 R-13：私有头统一后缀 `_p.h`。改动本文件属于高风险区（AGENTS.md §4
 * "异步生命周期"），须补 A-01～A-17 相关用例。
 *
 * 线程：非 QObject，无独立线程亲和；所有访问都发生在 Client 线程（R-7）。
 * 生命周期：由 Client 独占持有（QScopedPointer），析构在 src/core/Client.cpp 定义。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_CLIENT_P_H
#define AXON_CLIENT_P_H

#include <QtCore/QList>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>

#include <Axon/Client.h>
#include <Axon/Config.h>
#include <Axon/LlmProvider.h>

#include "ToolRegistry.h"
#include "internal/AxonLog.h"
#include "internal/ThreadCheck.h"

class QThreadPool;

namespace axon {

class Tool;
class ToolApprovalHandler;

/**
 * @brief Client 的私有实现：库的装配产物与运行期服务。
 *
 * 所有权：
 * - 内置 provider（`create` 路径）由本对象独占（`QScopedPointer`）；
 * - 注入的 provider（`createWithProvider`）归宿主，本对象只保存裸指针；
 * - 内置工具对象由组合根创建、本对象接管并销毁（宿主注册的工具不归库，R-14）；
 * - `ToolRegistry` 只保存裸指针（R-14）；工具线程池归本对象。
 */
class ClientPrivate
{
public:
    Q_DECLARE_PUBLIC(Client)

    /**
     * @brief 取某个 Client 的私有实现（供 Session/Request 等核心域内部使用）。
     * @param[in] pClient 公开对象（非空）
     * @return 私有实现指针；`pClient` 为空时返回 nullptr
     * @note 依赖 `Q_DECLARE_PRIVATE(Client)` 生成的友元关系，不扩大公开 API。
     */
    static ClientPrivate *of(const Client *pClient);

    /**
     * @brief 构造私有实现。
     * @param[in] qPtr 对应的公开对象（非拥有）
     */
    explicit ClientPrivate(Client *qPtr);

    /// 析构：工具线程池有界等待、内置工具与内置 provider 释放（在 .cpp 定义）
    ~ClientPrivate();

    /**
     * @brief 装配：保存配置快照、注入 provider、注册内置工具并应用开关。
     * @param[in]  config       已通过 `validate()` 的配置
     * @param[in]  pProvider    协议实现（默认工厂或宿主注入）
     * @param[in]  ownsProvider true 表示由本对象独占（默认工厂创建的实例）；
     *                          false 表示所有权归宿主（`createWithProvider`）
     * @param[out] error        失败原因，可为 nullptr
     * @return true 装配成功；false 失败（已填 error）
     */
    bool initialize(const Config &config, LlmProvider *pProvider, bool ownsProvider, Error *error);

    /**
     * @brief 接管一个由库创建的工具对象（内置工具与 Schema 包装器），随本对象释放。
     * @param[in] pTool 工具对象（非空；所有权转移给本对象）
     */
    void adoptOwnedTool(Tool *pTool);

    /**
     * @brief 当前配置快照。
     * @return 配置引用（生命周期与本对象相同）
     */
    const Config &config() const;

    /**
     * @brief 协议实现。
     * @return provider 指针（非拥有；可能为空，表示装配失败或已拆除）
     */
    LlmProvider *provider() const;

    /**
     * @brief 工具注册表。
     * @return 注册表指针（非拥有；生命周期与本对象相同）
     */
    ToolRegistry *toolRegistry();

    /**
     * @brief 工具线程池（惰性创建，04 分册 §3.2）。
     * @return 线程池指针；创建失败时返回 nullptr
     */
    QThreadPool *toolPool();

    /**
     * @brief 宿主确认通道（未注册时为 nullptr，表示 fail-closed）。
     * @return handler 指针（非拥有）
     */
    ToolApprovalHandler *approvalHandler() const;

    /**
     * @brief 设置宿主确认通道（仅 Client 线程调用，已由 Client 校验线程）。
     * @param[in] pHandler 宿主实现；可为 nullptr（之后按拒绝处理）
     */
    void setApprovalHandler(ToolApprovalHandler *pHandler);

    /**
     * @brief 运行期覆盖 API Key（空串表示清除）。
     * @param[in] apiKey 新密钥（不落盘、不记日志）
     */
    void setApiKey(const QString &apiKey);

    /**
     * @brief 标记关闭中：此后拒绝新建会话与请求。
     */
    void markShuttingDown();

    /**
     * @brief 是否已进入关闭流程。
     * @return true 表示正在析构
     */
    bool isShuttingDown() const;

    /**
     * @brief 日志器（值语义，按配置的级别构造）。
     * @return 日志器引用
     */
    const internal::AxonLog &log() const;

    /**
     * @brief 线程亲和检查器。
     * @return 检查器引用
     */
    const internal::ThreadCheck &threadCheck() const;

    /**
     * @brief 内置工具是否因围栏为空而不可用（文件/Shell 的 fail-closed 口径）。
     * @return true 表示围栏未配置
     */
    bool isWorkspaceMissing() const;

private:
    Q_DISABLE_COPY(ClientPrivate)

    /**
     * @brief 从组合根取"配置已启用"的内置工具并注册：过滤、未启用即释放、围栏为空则保持关闭。
     * @param[out] error 失败原因，可为 nullptr
     * @return true 成功
     */
    bool registerBuiltinTools(Error *error);

    /**
     * @brief 释放本对象拥有的工具对象（内置工具与包装器）。
     */
    void destroyOwnedTools();

    /**
     * @brief 停止工具线程池（有界等待，超时记 critical，04 分册 §3.2）。
     */
    void shutdownToolPool();

    Client *const q_ptr;                     ///< 公开对象（非拥有；q_func() 由 Q_DECLARE_PUBLIC 生成）
    Config m_config;                         ///< 配置快照（含运行期覆盖后的密钥）
    QScopedPointer<LlmProvider> m_ownedProvider;  ///< 内置 provider（仅 create 路径持有）
    LlmProvider *m_pProvider = nullptr;      ///< 当前 provider（非拥有；指向上面或宿主注入的实现）
    ToolRegistry m_registry;                 ///< 工具注册表（不拥有 Tool，R-14）
    QList<Tool *> m_ownedTools;              ///< 库创建的工具对象（内置工具 + Schema 包装器）
    QThreadPool *m_pToolPool = nullptr;      ///< 工具线程池（惰性创建；本对象拥有）
    ToolApprovalHandler *m_pApprovalHandler = nullptr;  ///< 宿主确认通道（非拥有）
    internal::AxonLog m_log;                 ///< 日志器（按配置级别）
    internal::ThreadCheck m_threadCheck;     ///< 线程亲和检查器（创建线程即 Client 线程）
    bool m_shuttingDown = false;             ///< 是否已进入关闭流程
};

} // namespace axon

#endif // AXON_CLIENT_P_H
