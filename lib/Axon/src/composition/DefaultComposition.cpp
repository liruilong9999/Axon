/**
 * @file   DefaultComposition.cpp
 * @brief  库内唯一默认装配入口实现：默认协议 provider（QtNetwork 传输 + OpenAI 兼容适配器）
 *         与四个内置工具的工厂。
 *
 * 设计依据：docs/design_zh.md §2.4、01 分册 §2.5/§6、02 分册 §2.4/§5.3、03 分册 §2.3、
 * 04 分册 §3.6、裁决 R-13（组合根唯一 new 具体适配器）。
 *
 * 所有权（t58 裁决，重要）：
 * - `createOpenAiCompatibleProvider()` 按测试契约**不接管** `IHttpTransport*`，要求
 *   传输活得比协议适配器久；
 * - 而 `ClientPrivate` 只接管一个 `LlmProvider*`（`QScopedPointer<LlmProvider>`），
 *   不感知传输。因此本 TU 用 `DefaultProviderWrapper`（委托 provider）把二者合成一个
 *   对象：成员声明顺序 `m_transport` → `m_provider`，析构按逆序执行，**先销毁协议
 *   适配器、再销毁传输**，满足"传输生命周期不短于 provider"；
 * - 内置工具工厂返回的 `Tool*` 由调用方（Client）拥有并负责 delete（R4：核心域不再
 *   include/`new` 适配器工具）；
 * - 失败（内存不足、适配器构造异常）一律收口为 `Error{InternalError}` 并返回 `nullptr`，
 *   异常不穿透到 `Client::create`（AGENTS.md §9 不变量 7）。
 *
 * 约束：本文件是唯一允许 new 具体适配器的翻译单元；无全局状态、不读文件/环境变量、
 * 不发起网络请求（`QNetworkAccessManager` 惰性创建）。必须与 Client 同线程调用。
 *
 * 未编译验证（仓库无 C++/Qt 套件）。
 */
#include "DefaultComposition.h"

#include <QtCore/QScopedPointer>
#include <QtCore/QString>

#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/LlmProvider.h>
#include <Axon/Tool.h>

#include "adapter/net/QtNetworkTransport.h"
#include "adapter/protocol/OpenAiCompatibleProvider.h"
#include "adapter/tools/FileReadTool.h"
#include "adapter/tools/FileWriteTool.h"
#include "adapter/tools/OsInfoTool.h"
#include "adapter/tools/ShellExecTool.h"

namespace axon {
namespace internal {

namespace {

/**
 * @brief 组合根内的委托 provider：把传输与协议适配器合成一个对外 `LlmProvider`。
 *
 * 为什么需要它：协议工厂不拥有传输，而 Client 只接管一个 `LlmProvider*`；
 * 本类把两者收在一个对象里，由**成员声明顺序**保证销毁顺序：
 * `m_transport` 先声明 → 后析构，因此协议适配器先销毁、传输后销毁，
 * 满足"transport 生命周期必须长于 provider"的契约（见文件头注释）。
 *
 * 异常安全：两个成员都在构造初始化列表里创建；任一成员创建失败时，已构造的成员
 * 由 C++ 自动析构（先构造的 transport 会被释放），不存在半成品泄漏。
 *
 * 线程：与 Client 同线程创建与使用；`sendChat` / `cancel` 直接转发给内部适配器。
 */
class DefaultProviderWrapper final : public LlmProvider
{
public:
    /**
     * @brief 按配置创建传输与协议适配器（所有权归本对象）。
     * @param config 后端配置快照（只读）
     */
    explicit DefaultProviderWrapper(const ProviderConfig &config)
        : m_transport(new QtNetworkTransport(config.connectTimeoutMs))
        , m_provider(createOpenAiCompatibleProvider(config, m_transport.data()))
    {
    }

    /// 析构：按成员逆序先销毁协议适配器，再销毁传输（传输先声明故后析构）
    ~DefaultProviderWrapper() override = default;

    /**
     * @brief 两个成员是否都已创建（协议工厂按契约恒非空，这里只做防御性检查）。
     * @return true 可正常转发；false 装配不完整，调用方应放弃该对象
     */
    bool isComplete() const
    {
        return nullptr != m_provider.data();
    }

    /**
     * @brief 发起对话请求（转发给内部协议适配器）。
     * @param request 请求值对象
     * @param pSink   事件接收方
     * @return 请求标识；0 表示拒绝受理（由核心域据自身校验报错）
     */
    quint64 sendChat(const ChatRequest &request, ILlmSink *pSink) override
    {
        return m_provider->sendChat(request, pSink);
    }

    /**
     * @brief 取消请求（转发给内部协议适配器；未知 id 为幂等空操作）。
     * @param requestId 请求标识
     */
    void cancel(quint64 requestId) override
    {
        m_provider->cancel(requestId);
    }

private:
    /// 传输：先声明 → 后析构，保证生命周期不短于协议适配器
    QScopedPointer<QtNetworkTransport> m_transport;

    /// 协议适配器：不拥有传输，析构时先于传输发生
    QScopedPointer<LlmProvider> m_provider;
};

} // namespace

LlmProvider *createDefaultProvider(const Config &config, Error *error)
{
    // 装配期不做配置校验（Client::create 已用 Config::validate 校验过），只负责"造得出来"。
    try
    {
        // 委托 provider 内部依次创建传输与协议适配器（成员声明顺序保证传输后析构）
        QScopedPointer<DefaultProviderWrapper> wrapper(
            new DefaultProviderWrapper(config.provider));
        if (false == wrapper->isComplete())
        {
            if (nullptr != error)
            {
                error->code = ErrorCode::InternalError;
                error->message = QString("默认协议实现装配失败：协议适配器工厂返回空指针");
            }
            return nullptr;
        }
        return wrapper.take();
    }
    catch (...)
    {
        // 公共边界收口：内存不足或适配器构造异常都不穿透到 Client::create
        if (nullptr != error)
        {
            error->code = ErrorCode::InternalError;
            error->message = QString("默认协议实现装配失败：内存不足或适配器构造异常");
        }
        return nullptr;
    }
}

QList<Tool *> createBuiltinTools(const Config &config)
{
    QList<Tool *> tools;

    // 先预留容量：后续 append 不再分配，异常只可能来自 new，便于下面统一清理
    tools.reserve(4);

    try
    {
        // 仅创建宿主显式开启的内置工具（默认全关；03 分册 §2.3）。
        // 顺序固定为 os_info、file_read、file_write、shell_exec（与头文件承诺一致）。
        if (true == config.tools.osInfo.enabled)
        {
            tools.append(new OsInfoTool(config.tools.osInfo));
        }
        if (true == config.tools.fileRead.enabled)
        {
            tools.append(new FileReadTool(config.tools.fileRead, config.tools.workspaceRoot));
        }
        if (true == config.tools.fileWrite.enabled)
        {
            tools.append(new FileWriteTool(config.tools.fileWrite, config.tools.workspaceRoot));
        }
        if (true == config.tools.shell.enabled)
        {
            tools.append(new ShellExecTool(config.tools.shell, config.tools.workspaceRoot));
        }
    }
    catch (...)
    {
        // 半成品先释放，再把异常交给 Client::create 的公共边界收口（AGENTS.md §9 不变量 7）
        for (int index = 0; index < tools.size(); ++index)
        {
            delete tools.at(index);
        }
        tools.clear();
        throw;
    }

    return tools;
}

} // namespace internal
} // namespace axon
