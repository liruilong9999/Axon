/**
 * @file   Axon.h
 * @brief  汇总 include（便利头）：一次引入全部 12 个公开头。
 *
 * 设计依据：docs/design_zh.md §3.1、01 分册 §3.1。
 *
 * 用途与取舍：
 * - 示例、演示与集成自检可以只 `#include <Axon/Axon.h>`；对编译时间敏感的
 *   库或大工程应改为按需 include 具体头（本头不做任何额外声明，只做聚合）。
 * - 本头与其他公开头一样**只依赖 QtCore**；各头自身也必须自包含（阶段 2 的
 *   HeaderHygiene 守卫逐头单独编译，守卫失败即阻断，见 01 分册 §5.5）。
 */
#ifndef AXON_AXON_H
#define AXON_AXON_H

// 基础：导出宏、版本、值类型与错误（其余头都会用到）
#include <Axon/Export.h>
#include <Axon/Version.h>
#include <Axon/Types.h>
#include <Axon/Error.h>

// 配置：后端参数、整体配置、安全策略
#include <Axon/ProviderConfig.h>
#include <Axon/Config.h>
#include <Axon/ToolPolicy.h>

// 端口：工具端口与确认通道、协议端口（可替换后端）
#include <Axon/Tool.h>
#include <Axon/LlmProvider.h>

// 门面与请求回合：Client → Session → Request
#include <Axon/Client.h>
#include <Axon/Session.h>
#include <Axon/Request.h>

#endif // AXON_AXON_H
