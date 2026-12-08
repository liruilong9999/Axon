/**
 * @file   tst_tool_policy.cpp
 * @brief  工具安全策略（ToolPolicy / ToolPolicyImpl）的表驱动契约测试（阶段 3，测试先行）。
 *
 * 设计依据：03 分册 §5.5（危险命令与宿主确认）、§8.3（T-17/T-18/T-19/T-32 前置条件）、
 *           主文档 §10.2。
 *
 * 覆盖（用例名 ↔ 设计编号）：
 * | 编号 | 用例 |
 * | --- | --- |
 * | T-17 | tier_data / tier（Deny/AskHost/Allow 三档 × 危险/无害命令） |
 * | 03 §4.2 | whitelist_data / whitelist（policy.allowedTools 白名单） |
 * | 03 §5.5.1 | confirmation_data / confirmation（requireConfirmationForWrite/Shell 开关） |
 * | 03 §5.6 | defaults（fail-closed 默认值） |
 *
 * 不覆盖（归其它用例文件，避免重复与越层）：
 * - T-18 确认超时：确认链路在 Request/Client 层 → `tst_approval.cpp`（A-16，1000 ms 合法下限）；
 * - T-19 未挂 handler：同上，`tst_approval.cpp` a16_noHandler_deniesImmediately；
 * - T-32 跨线程误用：`tst_async.cpp` a14_crossThreadCall_rejectedInRelease（qt-async 线）。
 *
 * 约束：纯值对象测试，不碰文件/进程/网络，不 sleep。
 *
 * 本文件**未编译验证**（阶段 3 仓库无 Qt 套件，见 AGENTS.md §3.1）。
 *
 * 阶段 4 落地签名（测试先行契约；实现若调整，须同步本文件并在评审记录中说明）：
 * ```cpp
 * // src/adapter/tools/ToolPolicyImpl.h
 * namespace axon {
 * enum class PolicyDecision { Allow, Deny, RequireConfirmation };
 * class ToolPolicyImpl
 * {
 * public:
 *     explicit ToolPolicyImpl(const ToolPolicy &policy);
 *     bool isDangerousCommand(const QString &command) const;
 *     // 判定顺序（03 §4.4/§5.5）：
 *     // 1) allowedTools 非空且不含该工具 → Deny
 *     // 2) shell_exec 命中危险命令：按档位 → Deny / RequireConfirmation / Allow
 *     // 3) requireConfirmationForShell（shell_exec）或 requireConfirmationForWrite（file_write）
 *     //    → RequireConfirmation
 *     // 4) 其余 → Allow
 *     PolicyDecision evaluate(const QString &toolName, const QJsonObject &arguments) const;
 * };
 * }
 * ```
 */
#include <QtCore/QJsonObject>
#include <QtCore/QStringList>
#include <QtTest/QtTest>

#include <Axon/Error.h>
#include <Axon/ToolPolicy.h>

// 阶段 4 落地：私有头在实现阶段创建；届时由 Tests/CMakeLists 统一 include 路径。
#include "../Axon/src/adapter/tools/ToolPolicyImpl.h"

namespace {

/// shell 工具参数
QJsonObject shellArgs(const QString &command)
{
    QJsonObject args;
    args.insert(QString("command"), command);
    return args;
}

/// 文件工具参数
QJsonObject fileArgs(const QString &path)
{
    QJsonObject args;
    args.insert(QString("path"), path);
    return args;
}

/// 把判定结果映射成稳定字符串（便于 QTest 数据表断言与失败信息阅读）
QString decisionName(axon::PolicyDecision decision)
{
    if (axon::PolicyDecision::Allow == decision)
    {
        return QString("allow");
    }
    if (axon::PolicyDecision::Deny == decision)
    {
        return QString("deny");
    }
    return QString("confirm");
}

/// 档位枚举 → 数据表整数值
axon::DangerousCommandPolicy tierFromIndex(int index)
{
    if (0 == index)
    {
        return axon::DangerousCommandPolicy::Deny;
    }
    if (1 == index)
    {
        return axon::DangerousCommandPolicy::AskHost;
    }
    return axon::DangerousCommandPolicy::Allow;
}

} // namespace

/**
 * @brief 策略判定契约测试类。
 */
class TstToolPolicy : public QObject
{
    Q_OBJECT

private slots:
    /// 默认策略：危险命令拒绝、普通命令放行
    void defaults();

    /// 空命令串不算危险命令（边界）
    void emptyCommandIsSafe();

    /// 白名单：非空时只放行列出的工具
    void whitelist_data();
    void whitelist();

    /// 档位表驱动：dangerous 命令 × Deny/AskHost/Allow
    void tier_data();
    void tier();

    /// 确认开关：每次写/每次 shell 均要求确认，且优先级低于拒绝档位
    void confirmation_data();
    void confirmation();

    /// 非内置工具不受内置危险命令规则影响
    void customToolIsNotBlockedByShellRules();
};

void TstToolPolicy::defaults()
{
    axon::ToolPolicy policy;  // 默认：Deny + 不强制确认 + 空白名单
    axon::ToolPolicyImpl impl(policy);

    QCOMPARE(QString("allow"), decisionName(impl.evaluate(QString("file_read"),
                                                          fileArgs(QString("a.txt")))));
    QCOMPARE(QString("deny"), decisionName(impl.evaluate(QString("shell_exec"),
                                                         shellArgs(QString("rm -rf /tmp/x")))));
    QCOMPARE(QString("allow"), decisionName(impl.evaluate(QString("shell_exec"),
                                                          shellArgs(QString("echo hello")))));
}

void TstToolPolicy::emptyCommandIsSafe()
{
    axon::ToolPolicyImpl impl{axon::ToolPolicy()};
    QCOMPARE(false, impl.isDangerousCommand(QString()));
    QCOMPARE(false, impl.isDangerousCommand(QString("   ")));
}

void TstToolPolicy::whitelist_data()
{
    QTest::addColumn<QString>("toolName");
    QTest::addColumn<QStringList>("allowedTools");
    QTest::addColumn<QString>("expected");

    QTest::newRow("empty whitelist allows all") << QString("shell_exec") << QStringList()
                                                << QString("allow");
    QTest::newRow("listed tool allowed") << QString("file_read")
                                         << (QStringList() << QString("file_read"))
                                         << QString("allow");
    QTest::newRow("unlisted tool denied") << QString("shell_exec")
                                          << (QStringList() << QString("file_read"))
                                          << QString("deny");
    QTest::newRow("unlisted file_write denied") << QString("file_write")
                                                << (QStringList() << QString("file_read"))
                                                << QString("deny");
}

void TstToolPolicy::whitelist()
{
    QFETCH(QString, toolName);
    QFETCH(QStringList, allowedTools);
    QFETCH(QString, expected);

    axon::ToolPolicy policy;
    policy.allowedTools = allowedTools;
    axon::ToolPolicyImpl impl(policy);

    QJsonObject args = fileArgs(QString("a.txt"));
    if (QString("shell_exec") == toolName)
    {
        args = shellArgs(QString("echo hello"));
    }
    QCOMPARE(expected, decisionName(impl.evaluate(toolName, args)));
}

void TstToolPolicy::tier_data()
{
    QTest::addColumn<int>("tierIndex");
    QTest::addColumn<QString>("command");
    QTest::addColumn<QString>("expected");

    QTest::newRow("deny + dangerous") << 0 << QString("rm -rf /tmp/x") << QString("deny");
    QTest::newRow("ask + dangerous") << 1 << QString("rm -rf /tmp/x") << QString("confirm");
    QTest::newRow("allow + dangerous") << 2 << QString("rm -rf /tmp/x") << QString("allow");
    QTest::newRow("deny + benign") << 0 << QString("echo hello") << QString("allow");
    QTest::newRow("ask + benign") << 1 << QString("echo hello") << QString("allow");
    QTest::newRow("allow + benign") << 2 << QString("echo hello") << QString("allow");
}

void TstToolPolicy::tier()
{
    QFETCH(int, tierIndex);
    QFETCH(QString, command);
    QFETCH(QString, expected);

    axon::ToolPolicy policy;
    policy.dangerousCommandPolicy = tierFromIndex(tierIndex);
    axon::ToolPolicyImpl impl(policy);

    QCOMPARE(expected, decisionName(impl.evaluate(QString("shell_exec"), shellArgs(command))));
}

void TstToolPolicy::confirmation_data()
{
    QTest::addColumn<QString>("toolName");
    QTest::addColumn<bool>("requireShell");
    QTest::addColumn<bool>("requireWrite");
    QTest::addColumn<QString>("command");
    QTest::addColumn<int>("tierIndex");
    QTest::addColumn<QString>("expected");

    QTest::newRow("confirm every shell") << QString("shell_exec") << true << false
                                         << QString("echo hello") << 0 << QString("confirm");
    QTest::newRow("confirm every write") << QString("file_write") << false << true
                                         << QString("") << 0 << QString("confirm");
    QTest::newRow("file_read unaffected") << QString("file_read") << true << true
                                          << QString("") << 0 << QString("allow");
    // 危险命令在 Deny 档位仍直接拒绝：拒绝优先级高于确认
    QTest::newRow("deny wins over confirm") << QString("shell_exec") << true << false
                                            << QString("rm -rf /tmp/x") << 0 << QString("deny");
    // AskHost 档位 + 强制确认：仍是一个确认请求，不重复升级
    QTest::newRow("ask + confirm stays confirm") << QString("shell_exec") << true << false
                                                 << QString("rm -rf /tmp/x") << 1
                                                 << QString("confirm");
}

void TstToolPolicy::confirmation()
{
    QFETCH(QString, toolName);
    QFETCH(bool, requireShell);
    QFETCH(bool, requireWrite);
    QFETCH(QString, command);
    QFETCH(int, tierIndex);
    QFETCH(QString, expected);

    axon::ToolPolicy policy;
    policy.requireConfirmationForShell = requireShell;
    policy.requireConfirmationForWrite = requireWrite;
    policy.dangerousCommandPolicy = tierFromIndex(tierIndex);
    axon::ToolPolicyImpl impl(policy);

    QJsonObject args;
    if (QString("shell_exec") == toolName)
    {
        args = shellArgs(command);
    }
    else
    {
        args = fileArgs(QString("a.txt"));
    }
    QCOMPARE(expected, decisionName(impl.evaluate(toolName, args)));
}

void TstToolPolicy::customToolIsNotBlockedByShellRules()
{
    axon::ToolPolicy policy;
    policy.requireConfirmationForShell = true;
    policy.requireConfirmationForWrite = true;
    axon::ToolPolicyImpl impl(policy);

    // 自定义工具不受内置危险命令与确认开关影响（策略只描述内置工具；宿主自定义工具自管）
    QCOMPARE(QString("allow"), decisionName(impl.evaluate(QString("my_query_tool"),
                                                          shellArgs(QString("rm -rf /tmp/x")))));
}

QTEST_GUILESS_MAIN(TstToolPolicy)

#include "tst_tool_policy.moc"
