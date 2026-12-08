/**
 * @file   ToolPolicyImpl.cpp
 * @brief  工具安全策略判定的实现。
 *
 * 设计依据：03 分册 §4.4（启用判定流程）、§5.5.1/§5.5.3、`lib/Tests/tst_tool_policy.cpp`。
 *
 * 判定顺序与测试用例的对应关系：
 * - `defaults`：默认 Deny 档 → 危险命令 deny；普通命令 allow；file_read 不受影响；
 * - `whitelist`：白名单非空且未列出 → deny（对内置与自定义工具一致）；
 * - `tier`：危险命令 × Deny/AskHost/Allow → deny / confirm / allow；
 * - `confirmation`：确认开关只影响 shell_exec 与 file_write；拒绝优先级高于确认；
 * - `customToolIsNotBlockedByShellRules`：危险命令规则与确认开关只描述内置工具，
 *   自定义工具即使参数里带 `command` 也不受它们影响（宿主自管）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "ToolPolicyImpl.h"

#include "ShellCommandGuard.h"

namespace axon {

namespace {

/// shell 工具名（与内置工具实现里的 name() 保持一致）
const char *const kShellToolName = "shell_exec";

/// 写文件工具名
const char *const kWriteToolName = "file_write";

/**
 * @brief 从 JSON 参数里取字符串字段。
 * @param[in] arguments 参数对象
 * @param[in] key       字段名
 * @return 字段为字符串时返回其值；缺失或类型不符时返回空串
 */
QString stringArgument(const QJsonObject &arguments, const QString &key)
{
    const QJsonValue value = arguments.value(key);
    if (false == value.isString())
    {
        return QString();
    }
    return value.toString();
}

} // namespace

ToolPolicyImpl::ToolPolicyImpl(const ToolPolicy &policy)
    : m_policy(policy)
{
}

bool ToolPolicyImpl::isDangerousCommand(const QString &command) const
{
    // 危险命令规则与档位无关：命中即"危险"，档位决定后续处理
    return ShellCommandGuard::isDangerous(command);
}

PolicyDecision ToolPolicyImpl::evaluate(const QString &toolName,
                                        const QJsonObject &arguments) const
{
    // 1) 白名单：非空时仅放行列出的工具（03 §4.2 的"当前可用"定义之一）
    if (false == m_policy.allowedTools.isEmpty())
    {
        if (false == m_policy.allowedTools.contains(toolName))
        {
            return PolicyDecision::Deny;
        }
    }

    const bool isShellTool = (QString::fromLatin1(kShellToolName) == toolName);

    // 2) 危险命令档位：只对内置 shell_exec 生效（自定义工具自管）
    if (true == isShellTool)
    {
        const QString command = shellCommandOf(arguments);
        if (true == ShellCommandGuard::isDangerous(command))
        {
            if (DangerousCommandPolicy::Deny == m_policy.dangerousCommandPolicy)
            {
                // 默认档位：命中即拒绝（fail-closed）
                return PolicyDecision::Deny;
            }
            if (DangerousCommandPolicy::AskHost == m_policy.dangerousCommandPolicy)
            {
                // 命中即请求宿主确认（拒答/超时仍按拒绝处理，链路在 Request 层）
                return PolicyDecision::RequireConfirmation;
            }
            // Allow 档：不按规则拦截，继续走下面的确认开关
        }
    }

    // 3) 强制确认开关：每次 shell / 每次写文件都要宿主确认
    if ((true == isShellTool) && (true == m_policy.requireConfirmationForShell))
    {
        return PolicyDecision::RequireConfirmation;
    }
    if ((QString::fromLatin1(kWriteToolName) == toolName)
        && (true == m_policy.requireConfirmationForWrite))
    {
        return PolicyDecision::RequireConfirmation;
    }

    // 4) 其余放行（file_read / os_info / 自定义工具默认不受策略拦截）
    return PolicyDecision::Allow;
}

QString ToolPolicyImpl::confirmationReason(const QString &toolName,
                                           const QJsonObject &arguments) const
{
    if (PolicyDecision::RequireConfirmation != evaluate(toolName, arguments))
    {
        return QString();
    }

    // 危险命令命中：带上中文类别，宿主据此决定是否放行
    if (QString::fromLatin1(kShellToolName) == toolName)
    {
        const QString category = ShellCommandGuard::matchReason(shellCommandOf(arguments));
        if (false == category.isEmpty())
        {
            return QString("命中危险命令规则：%1").arg(category);
        }
        return QString("shell 命令执行需要宿主确认");
    }
    if (QString::fromLatin1(kWriteToolName) == toolName)
    {
        return QString("写文件需要宿主确认");
    }
    return QString("工具调用需要宿主确认");
}

QString ToolPolicyImpl::shellCommandOf(const QJsonObject &arguments) const
{
    return stringArgument(arguments, QString("command"));
}

} // namespace axon
