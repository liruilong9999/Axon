/**
 * @file   OpenAiCompatibleProvider.h
 * @brief  内置协议适配器工厂：OpenAI 兼容族（DeepSeek / OpenAI / vLLM / Ollama / 自建网关）。
 *
 * 设计依据：02 分册 §2（端口）、§2.4（自定义厂商）、§3（协议）、§8.3（P 矩阵）、
 * 主文档 §11.1（文件清单）、裁决 R-2 / R-5 / R-7 / R-9 / R-13。
 *
 * 定位：这是**私有**实现头（`src/adapter/protocol/`），不进 `include/Axon/`；
 * 对外的可插拔点仍是公开端口 `axon::LlmProvider`。
 *
 * 与传输端口的关系：本头只**前置声明** `axon::IHttpTransport`，不包含
 * `src/adapter/net/IHttpTransport.h`——协议层只依赖端口形状，不碰传输实现
 * （分层守卫：协议适配器不得引用传输适配器私有头；QtNetwork 只出现在 `adapter/net/`）。
 *
 * 职责边界（02 §3.2 规则 4、P-20）：适配器只把 `ChatRequest::extraBody` 原样并入请求顶层，
 * **不读也不二次合并** `ProviderConfig::extraBody`——合并由核心域在组装 `ChatRequest` 时完成。
 *
 * 线程：返回的 provider 绑定**创建它的线程**；`sendChat` / `cancel` 必须在该线程调用，
 * 跨线程属使用方误用（Debug 断言；Release 返回 0 且不回回调，R-7）。
 */
#ifndef AXON_OPENAICOMPATIBLEPROVIDER_H
#define AXON_OPENAICOMPATIBLEPROVIDER_H

#include <Axon/LlmProvider.h>
#include <Axon/ProviderConfig.h>

namespace axon {

class IHttpTransport;  ///< 内部传输端口（实现见 `src/adapter/net/`；本头只前置声明）

/**
 * @brief 创建 OpenAI 兼容协议适配器（堆分配，调用方独占所有权）。
 *
 * 工厂**只装配、不做配置校验**（工厂返回值没有错误通道）：非法 `baseUrl`、缺密钥等
 * 本地错误一律落到 `sendChat` 返回 0，且**不发请求、不回调 sink**（P-02/P-03/P-16）。
 *
 * @param config     后端配置快照（只读；密钥、超时、`extraHeaders` 都在这里）
 * @param pTransport 内部传输端口；**不接管所有权**，生命周期必须长于返回值；
 *                   为 `nullptr` 时所有 `sendChat` 都会被拒绝受理（记 critical 日志）
 * @return 新建 provider（恒非空）；用 `QScopedPointer<LlmProvider>` 或 `delete` 释放
 *
 * @note 必须在该 provider 将要工作的线程创建（内部定时器与传输回调都绑定该线程）。
 * @note 析构时对所有在途请求做 `abort`，并**不再投递**任何事件（02 §2.3 销毁顺序）。
 */
LlmProvider *createOpenAiCompatibleProvider(const ProviderConfig &config, IHttpTransport *pTransport);

} // namespace axon

#endif // AXON_OPENAICOMPATIBLEPROVIDER_H
