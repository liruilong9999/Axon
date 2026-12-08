/**
 * @file   ToolPolicyImpl.h
 * @brief  工具安全策略的判定实现（内部领域策略）：白名单 → 危险命令档位 → 确认开关。
 *
 * 设计依据：03 分册 §4.2/§4.4（启用判定流程）、§5.5（危险命令与宿主确认）、
 *           §8.3（T-17/T-32）、主文档 §2.3 R4（分层规则）与 `lib/Tests/tst_tool_policy.cpp` 的契约。
 *
 * 归属：纯 QtCore 领域策略、无 I/O，按 R4 上提到 `src/internal/`：
 * — `src/core/ToolExecutor.cpp` 直接包含本头（核心域不 include 适配器私有头）；
 * — `src/adapter/tools/ToolPolicyImpl.h` 是转发头，只为维持阶段 3 测试契约路径（测试不可改）。
 *
 * 职责边界：
 * - 本类**只判定**，不等待、不弹窗、不创建 `ToolApprovalReply`（库无 UI，R4/C-5）；
 *   "需确认"的异步应答链路属于 Request/Client 层（03 分册 §5.5.2）；
 * - "当前可用"（注册 ∧ 启用 ∧ 未被 `tools.disabled`/`policy.allowedTools` 排除）
 *   由 `ToolRegistry` 负责；本类只处理 `policy.allowedTools` 这一层；
 * - 判定顺序（与 tst_tool_policy 的用例逐条一致）：
 *   1) 白名单非空且不含该工具 → Deny；
 *   2) `shell_exec` 命中危险命令 → 按档位 Deny / RequireConfirmation / Allow；
 *   3) `requireConfirmationForShell`（shell_exec）/ `requireConfirmationForWrite`（file_write）
 *      → RequireConfirmation；
 *   4) 其余 → Allow。
 *
 * 线程：值对象（构造后只读），可在 Client 线程与工具线程使用。
 *
 * 本文件是内部头（`src/internal/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_INTERNAL_TOOLPOLICYIMPL_H
#define AXON_INTERNAL_TOOLPOLICYIMPL_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <Axon/ToolPolicy.h>

namespace axon {

/**
 * @brief 一次工具调用的策略判定结果。
 */
enum class PolicyDecision
{
    Allow,               ///< 放行：可直接提交工具线程执行
    Deny,                ///< 拒绝：回填 `ToolPolicyDenied`，工具不得执行
    RequireConfirmation  ///< 需宿主确认：Request 层先走异步确认，批准后再执行
};

/**
 * @brief `ToolPolicy` 值对象的判定器（无状态规则，可拷贝）。
 */
class ToolPolicyImpl
{
public:
    /**
     * @brief 构造判定器。
     * @param[in] policy 配置注入的安全策略（值拷贝，构造后只读）
     */
    explicit ToolPolicyImpl(const ToolPolicy &policy);

    /**
     * @brief 判断命令是否命中危险命令规则。
     * @param[in] command 模型给出的单一命令字符串
     * @return true 命中；false 未命中（空串与纯空白恒为 false）
     * @note 与档位无关：档位只决定"命中之后"怎么处理（见 evaluate）。
     */
    bool isDangerousCommand(const QString &command) const;

    /**
     * @brief 判定一次工具调用。
     * @param[in] toolName  工具名（如 `shell_exec` / `file_write`）
     * @param[in] arguments 已通过 Schema 校验的参数（shell 从这里取 `command`）
     * @return 放行 / 拒绝 / 需宿主确认
     * @note 只做判定，不执行、不阻塞、不等待宿主应答。
     */
    PolicyDecision evaluate(const QString &toolName, const QJsonObject &arguments) const;

    /**
     * @brief 生成"为何需要确认"的中文原因（供 `ToolCallInfo::reason` 与日志使用）。
     * @param[in] toolName  工具名
     * @param[in] arguments 参数
     * @return 中文原因；`evaluate()` 不返回 RequireConfirmation 时为空串
     */
    QString confirmationReason(const QString &toolName, const QJsonObject &arguments) const;

private:
    /**
     * @brief 从 shell 参数里取命令字符串（非字符串/缺失时返回空串）。
     * @param[in] arguments shell_exec 的参数对象
     * @return 命令文本；缺失或类型不符时为空串
     */
    QString shellCommandOf(const QJsonObject &arguments) const;

    ToolPolicy m_policy;  ///< 注入的策略快照（值成员，构造后只读）
};

} // namespace axon

#endif // AXON_INTERNAL_TOOLPOLICYIMPL_H
