/**
 * @file   ShellCommandGuard.h
 * @brief  危险命令规则表（内部领域策略）：大小写不敏感的正则匹配 + 中文命中原因。
 *
 * 设计依据：03 分册 §5.5.3（默认危险命令规则表）、§8.3 的 T-17（表驱动 31 条危险样本 +
 *           5 条无害反例）、§5.5.1（ToolPolicy 档位）、主文档 §2.3 R4（分层规则）。
 *
 * 归属：纯 QtCore 领域策略、无 I/O，按 R4 上提到 `src/internal/`：
 * — `src/core/ToolExecutor.cpp` 直接包含本头（核心域不 include 适配器私有头）；
 * — `src/adapter/tools/ToolPolicyImpl.h` 是转发头，只为维持阶段 3 测试契约路径（测试不可改）。
 *
 * 职责边界：
 * - 本类只回答"这条命令命中了哪条危险规则"，**不做**放行/拒绝决定；
 *   档位映射（Deny/AskHost/Allow）与宿主确认由 `ToolPolicyImpl` / Request 层负责；
 * - 规则表是启发式的黑名单，只能降低风险、不能证明安全（03 分册 §5.5.3 的明确声明）：
 *   变形、别名、脚本文件都能绕过，真正的护栏是"默认关闭 + 宿主确认"。
 *
 * 线程：纯函数 + 静态规则表（构造一次、之后只读），可在任意线程调用。
 *
 * 本文件是内部头（`src/internal/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_INTERNAL_SHELLCOMMANDGUARD_H
#define AXON_INTERNAL_SHELLCOMMANDGUARD_H

#include <QtCore/QString>

namespace axon {

/**
 * @brief 危险命令规则表：正则匹配 + 命中类别（中文）。
 *
 * 命中类别与 03 分册 §5.5.3 的八类一一对应：递归删除、磁盘/分区、关机/重启、
 * 远程脚本执行、账户/权限、服务/计划任务/注册表、下载器、越界重定向。
 */
class ShellCommandGuard
{
public:
    /// 构造（无状态；保留构造函数是为了与设计文档里的类形态一致）
    ShellCommandGuard() = default;

    /**
     * @brief 判断命令是否命中危险规则。
     * @param[in] command 模型给出的单一命令字符串（可含管道/重定向）
     * @return true 命中任一危险规则；false 未命中（空串与纯空白一律未命中）
     * @note 大小写不敏感；只做字符串判定，不执行命令、不访问文件系统。
     */
    static bool isDangerous(const QString &command);

    /**
     * @brief 取出命中原因（用于 `ToolCallInfo::reason` 与日志）。
     * @param[in] command 模型给出的单一命令字符串
     * @return 中文类别（如"递归删除"）；未命中时为空串
     */
    static QString matchReason(const QString &command);
};

} // namespace axon

#endif // AXON_INTERNAL_SHELLCOMMANDGUARD_H
