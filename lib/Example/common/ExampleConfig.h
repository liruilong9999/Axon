/**
 * @file   ExampleConfig.h
 * @brief  示例侧配置装载（example 自己的 I/O）：读 config.json、合并环境变量，产出 axon::Config。
 *
 * 设计依据：docs/design_zh.md §6.1/§6.4、01 分册 §2.5/§6、02 分册 §4.3、
 * AGENTS.md §9 不变量 3。
 *
 * 边界（重要）：
 * - **库内不读文件、不读环境变量、无全局配置**；本文件是 example 的应用侧代码，
 *   允许使用 `QFile` / `qgetenv`，属于"配置从哪来"的职责（03 分册 §6.1）；
 * - 读取顺序：文件 JSON → `Config::fromJson`（DeepSeek 预设打底 + 文件字段覆盖）→
 *   `Config::validate`；
 * - 密钥**永不写进 JSON**：只从 `provider.apiKeyEnv` 指向的环境变量读取并
 *   `ProviderConfig::setApiKey()`；本文件不打印密钥，也不把密钥写回任何文件；
 * - 失败不静默降级：返回 false 并给出中文错误消息，由示例决定如何提示/退出。
 *
 * 本文件未编译验证（仓库无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_EXAMPLE_EXAMPLECONFIG_H
#define AXON_EXAMPLE_EXAMPLECONFIG_H

#include <QtCore/QString>

#include <Axon/Config.h>

/**
 * @brief 读取示例配置文件并构造 `axon::Config`。
 *
 * 流程：`QFile` 读取 → `QJsonDocument::fromJson` → `Config::fromJson`（纯转换）→
 * `Config::validate`。库返回的非致命告警（未知字段、空围栏下启用文件/Shell 工具等）
 * 以 `[example.config]` 前缀打到 Qt 日志。
 *
 * @param[in]  path         配置文件路径（JSON，UTF-8；由 example 维护）
 * @param[out] out          解析结果；**仅成功时写入**，失败时不写半成品
 * @param[out] errorMessage 失败原因（中文、不含密钥），可为 `nullptr`
 * @return true 成功；false 失败（路径为空/文件打不开/JSON 非法/字段非法/校验失败）
 * @note 本函数不做环境变量合并，密钥注入请随后调用 `applyEnvironmentOverrides()`。
 */
bool loadExampleConfig(const QString &path, axon::Config *out, QString *errorMessage);

/**
 * @brief 按 `config.provider.apiKeyEnv` 读取环境变量并注入密钥。
 *
 * 语义：
 * - `apiKeyEnv` 为空 → 记 warning 并跳过；
 * - 环境变量未设置或为空 → 记 warning 并跳过（首次请求将由库以
 *   `ConfigMissingApiKey` 本地失败，不发起网络请求，R-3）；
 * - 非空 → `config->provider.setApiKey(...)`，只打印"来源变量名"，**绝不打印密钥**。
 *
 * @param[in,out] config 待注入的配置；`nullptr` 时直接返回（不改任何状态）
 * @note 密钥只在内存中按值传递：不写文件、不进日志、不进 JSON。
 */
void applyEnvironmentOverrides(axon::Config *config);

#endif // AXON_EXAMPLE_EXAMPLECONFIG_H
