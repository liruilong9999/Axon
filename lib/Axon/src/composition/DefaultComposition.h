/**
 * @file   DefaultComposition.h
 * @brief  库内唯一默认装配入口（composition root）的声明：默认协议 provider 与内置工具工厂。
 *
 * 设计依据：docs/design_zh.md §2.4、01 分册 §2.5/§6、02 分册 §2.4、03 分册 §2.3、
 * AGENTS.md §4（R4 分层）。
 *
 * 位置与职责：
 * - 实现文件 `src/composition/DefaultComposition.cpp` 是**唯一允许 new 具体适配器**
 *   的翻译单元（TU）：按 `Config` 构造 HTTP 传输、默认协议实现（DeepSeek / OpenAI 兼容）
 *   与四个内置工具（默认全关，仅 `enabled=true` 才创建）；
 * - 传输（`IHttpTransport` 的内部实现，QtNetwork）与协议适配器都由组合根**一起创建**，
 *   由组合根内的委托 provider 包装：成员声明顺序保证协议适配器先于传输析构，因此
 *   **传输生命周期不短于返回的 provider**；调用方拿到的 `LlmProvider *` 仍是自包含的：
 *   释放它即连带销毁适配器与传输；
 * - 内置工具列表的所有权归调用方（`Client`），由 Client 在销毁时逐个 delete；
 * - 核心域（`src/core/`）只认识端口 `LlmProvider` / `Tool`，通过本声明取默认实现，
 *   编译期不引入 QtNetwork 或适配器类型（R4：core 不再 new adapter 工具）。
 *
 * 本头只做声明，不 include QtNetwork、适配器或公开头：`LlmProvider` / `Tool` / `Config` /
 * `Error` 只用前置声明，`QList` 是 QtCore 值容器。因此 `core/Client.cpp` 包含它也不会把
 * 网络/适配器类型带进核心域编译单元（01 分册 §2.3 依赖规则）。
 * 具体装配与所有权见 `DefaultComposition.cpp`。
 */
#ifndef AXON_DEFAULTCOMPOSITION_H
#define AXON_DEFAULTCOMPOSITION_H

#include <QtCore/QList>

namespace axon {

class LlmProvider;  ///< 协议端口（公开头 `Axon/LlmProvider.h`）
class Tool;         ///< 工具端口（公开头 `Axon/Tool.h`）
struct Config;      ///< 全部配置值对象（公开头 `Axon/Config.h`）
struct Error;       ///< 错误值对象（公开头 `Axon/Error.h`）

namespace internal {

/**
 * @brief 创建默认协议实现（DeepSeek / OpenAI 兼容），内部同时创建并持有 HTTP 传输。
 * @param[in]  config 配置值对象；实现只读，不修改（装配期快照仍由 `Client` 私有实现保存）
 * @param[out] error  失败原因出参，可为 `nullptr`；成功时不写
 * @return 新建的委托 provider（包装协议适配器与传输）；失败返回 `nullptr` 并填 `error`
 *         （`InternalError`：内存不足或适配器构造异常）。
 *         返回值由调用方（`ClientPrivate`）以 `QScopedPointer<LlmProvider>` **独占接管**，
 *         析构时先销毁协议适配器、再销毁传输（传输生命周期不短于 provider）。
 * @note 只能在 `Client` 所属线程调用（provider 与传输都绑定该线程的亲和）。
 * @note 不发起网络请求、不读文件/环境变量、不做配置校验：校验属 `Client::create`，
 *       provider 只在 `sendChat` 时对 `provider.*` 字段做本地兜底。
 */
LlmProvider *createDefaultProvider(const Config &config, Error *error = nullptr);

/**
 * @brief 创建配置中已启用的内置工具（`os_info` / `file_read` / `file_write` / `shell_exec`）。
 *
 * 只创建 `enabled=true` 的工具（与 `Config.h` 中 `ToolsConfig::*::enabled` 默认 false 一致，
 * 03 分册 §2.3），四个都关闭时返回空列表。文件/Shell 工具的围栏取自
 * `config.tools.workspaceRoot`：本工厂**不因空围栏拒绝创建**（工具自身按 fail-closed
 * 在 `execute` 时返回 `ToolPathInvalid`），是否启用由调用方按"围栏为空则保持关闭"决定。
 *
 * @param[in] config 配置值对象（只读）
 * @return 新建工具列表；**调用方拥有并负责 delete**（`Client` 在销毁时逐个释放）。
 *         顺序固定为 os_info、file_read、file_write、shell_exec。
 * @note 只能在 `Client` 所属线程调用；不读文件/环境变量、不发起 I/O。
 */
QList<Tool *> createBuiltinTools(const Config &config);

} // namespace internal
} // namespace axon

#endif // AXON_DEFAULTCOMPOSITION_H
