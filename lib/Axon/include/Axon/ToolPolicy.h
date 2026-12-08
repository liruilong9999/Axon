/**
 * @file   ToolPolicy.h
 * @brief  工具安全策略值对象（policy value object），随 Config 注入。
 *
 * 设计依据：docs/design_zh.md §3.4/§5、03 分册 §5.5.1、01 分册 §3.1。
 *
 * 安全语义：策略的所有缺省值都取「拒绝」（fail-closed）——默认拦截危险命令、
 * 未注册确认处理器时按拒绝处理、确认超时按拒绝处理。本头仅依赖 QtCore，
 * 不引入网络/文件/进程类型。
 */
#ifndef AXON_TOOLPOLICY_H
#define AXON_TOOLPOLICY_H

#include <QtCore/QStringList>

namespace axon {

/**
 * @brief 危险命令档位（结构化枚举，默认 Deny）。
 */
enum class DangerousCommandPolicy
{
    Deny,     ///< 命中危险命令规则即拒绝（默认，fail-closed）
    AskHost,  ///< 命中规则即请求宿主确认；未注册 handler 或确认超时仍按拒绝处理
    Allow     ///< 不按规则拦截（仍需宿主显式开启 shell_exec，且受围栏/超时/输出上限约束）
};

/**
 * @brief 工具安全策略（值对象，无虚函数、无回调，可拷贝、可比较、可序列化）。
 *
 * 由配置（Config::policy）提供，核心域与工具执行器共同读取：
 * - 危险命令档位与确认开关由工具执行器使用；
 * - maxToolRounds 由核心域使用（一轮对话内最多工具轮数的上限）。
 *
 * 线程：值对象本身无状态归属；作为 Config 的一部分在 Client 线程读取。
 */
struct ToolPolicy
{
    DangerousCommandPolicy dangerousCommandPolicy = DangerousCommandPolicy::Deny;  ///< 危险命令档位，默认 Deny（命中规则即拒绝）
    bool requireConfirmationForWrite = false;  ///< 是否每次 file_write 都要求宿主确认；默认 false（仍受围栏与覆盖保护约束）
    bool requireConfirmationForShell = false;  ///< 是否每次 shell_exec 都要求宿主确认；默认 false（shell 本身默认关闭，需显式开启）
    int confirmationTimeoutMs = 30000;         ///< 宿主确认超时（毫秒），超时按拒绝处理（fail-closed）；范围 1000～300000，默认 30000
    int maxToolRounds = 5;                     ///< 一轮对话内最多工具轮数（核心域使用）；用尽后终止并报 ToolLoopExceeded；范围 1～20，默认 5
    QStringList allowedTools;                  ///< 工具白名单：非空时仅这些工具可用；为空表示按各工具 enabled 开关生效；默认空
};

} // namespace axon

#endif // AXON_TOOLPOLICY_H
