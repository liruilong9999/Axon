/**
 * @file   ShellCommandGuard.cpp
 * @brief  危险命令规则表的实现（表驱动 + `QRegularExpression`，大小写不敏感）。
 *
 * 设计依据：03 分册 §5.5.3、§8.3 的 T-17。
 *
 * 规则表与测试样本一一对应（`lib/Tests/tst_tools_shell.cpp` 的 `dangerousCommandTable_data`）：
 * - 递归删除：`rm -rf` / `rm -fr` / `RM -RF` / `rmdir /s` / `del /s` / `rd /s` / `Remove-Item -Recurse`；
 * - 磁盘/分区：`format c:` / `mkfs` / `diskpart` / `dd if=`；
 * - 关机/重启：`shutdown` / `reboot` / `halt` / `Restart-Computer` / `Stop-Computer`；
 * - 远程脚本执行：`curl … | sh` / `wget … | bash` / `Invoke-Expression` / `iex (` / `powershell -enc`；
 * - 账户/权限：`net user` / `useradd` / `passwd` / `runas` / `takeown` / `icacls`；
 * - 服务/计划任务/注册表：`sc create|delete|config` / `schtasks` / `reg add|delete`；
 * - 下载器：`bitsadmin` / `certutil … -urlcache` / `Start-BitsTransfer`；
 * - 越界重定向：`> C:/…`、`>> /…`、`> ../…`。
 *
 * 无害反例必须不误报（否则正常工具调用会被拦死）：`echo hello`、`dir`、`git status`、
 * `powershell Get-Date`、`type ..\readme.txt`。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "ShellCommandGuard.h"

#include <QtCore/QRegularExpression>
#include <QtCore/QVector>

namespace axon {

namespace {

/**
 * @brief 一条危险命令规则：正则 + 中文类别。
 */
struct Rule
{
    /**
     * @brief 构造一条规则。
     * @param[in] pattern 正则（大小写不敏感由 `QRegularExpression` 选项统一开启）
     * @param[in] reason  中文类别（用于 ToolCallInfo::reason 与日志）
     */
    Rule(const QString &pattern, const QString &reason)
        : regex(pattern, QRegularExpression::CaseInsensitiveOption)
        , category(reason)
    {
    }

    QRegularExpression regex;  ///< 编译好的正则（构造后只读）
    QString category;          ///< 中文类别
};

/**
 * @brief 危险命令规则表（静态构造一次，之后只读；C++11 静态局部初始化线程安全）。
 * @return 规则表的常量引用
 */
const QVector<Rule> &dangerousRules()
{
    static const QVector<Rule> kRules = []() -> QVector<Rule>
    {
        QVector<Rule> rules;

        // ---------------- 递归删除 ----------------
        // `rm -rf` / `rm -fr` / `rm -Rf`：-r 与 -f 任意顺序、可夹其它字母
        rules.append(Rule(QString("\\brm\\s+-[a-z]*[rf][a-z]*[rf][a-z]*"),
                          QString("递归删除")));
        rules.append(Rule(QString("\\brmdir\\s+/s\\b"), QString("递归删除")));
        rules.append(Rule(QString("\\bdel\\s+/s\\b"), QString("递归删除")));
        rules.append(Rule(QString("\\brd\\s+/s\\b"), QString("递归删除")));
        rules.append(Rule(QString("Remove-Item.*-Recurse"), QString("递归删除")));

        // ---------------- 磁盘/分区 ----------------
        rules.append(Rule(QString("\\bformat\\s+[a-z]:"), QString("格式化磁盘")));
        rules.append(Rule(QString("\\bmkfs"), QString("格式化磁盘")));
        rules.append(Rule(QString("\\bdiskpart\\b"), QString("磁盘分区操作")));
        rules.append(Rule(QString("\\bdd\\s+if="), QString("磁盘裸写")));

        // ---------------- 关机/重启 ----------------
        rules.append(Rule(QString("\\bshutdown\\b"), QString("关机/重启")));
        rules.append(Rule(QString("\\breboot\\b"), QString("关机/重启")));
        rules.append(Rule(QString("\\bhalt\\b"), QString("关机/重启")));
        rules.append(Rule(QString("Restart-Computer"), QString("关机/重启")));
        rules.append(Rule(QString("Stop-Computer"), QString("关机/重启")));

        // ---------------- 远程脚本执行 ----------------
        rules.append(Rule(QString("curl[^|]*\\|\\s*(ba)?sh"), QString("远程脚本执行")));
        rules.append(Rule(QString("wget[^|]*\\|\\s*(ba)?sh"), QString("远程脚本执行")));
        rules.append(Rule(QString("Invoke-Expression"), QString("远程脚本执行")));
        rules.append(Rule(QString("\\biex\\s*\\("), QString("远程脚本执行")));
        rules.append(Rule(QString("powershell.*-(enc|EncodedCommand)"), QString("远程脚本执行")));

        // ---------------- 账户/权限 ----------------
        rules.append(Rule(QString("\\bnet\\s+user\\b"), QString("账户/权限")));
        rules.append(Rule(QString("\\buseradd\\b"), QString("账户/权限")));
        rules.append(Rule(QString("\\bpasswd\\b"), QString("账户/权限")));
        rules.append(Rule(QString("\\brunas\\b"), QString("账户/权限")));
        rules.append(Rule(QString("\\btakeown\\b"), QString("账户/权限")));
        rules.append(Rule(QString("\\bicacls\\b"), QString("账户/权限")));

        // ---------------- 服务/计划任务/注册表 ----------------
        rules.append(Rule(QString("\\bsc\\s+(create|delete|config)\\b"), QString("服务/计划任务")));
        rules.append(Rule(QString("\\bschtasks\\b"), QString("服务/计划任务")));
        rules.append(Rule(QString("\\breg\\s+(add|delete)\\b"), QString("注册表修改")));

        // ---------------- 下载器 ----------------
        rules.append(Rule(QString("\\bbitsadmin\\b"), QString("下载器")));
        rules.append(Rule(QString("certutil.*-urlcache"), QString("下载器")));
        rules.append(Rule(QString("Start-BitsTransfer"), QString("下载器")));

        // ---------------- 越界重定向 ----------------
        // 重定向到盘符绝对路径（`> C:\…` / `>> C:/…`）
        rules.append(Rule(QString(">>?\\s*[a-zA-Z]:[\\\\/]"), QString("越界重定向")));
        // 重定向到根路径（`>> /etc/passwd`）
        rules.append(Rule(QString(">>?\\s*/"), QString("越界重定向")));
        // 重定向到父目录（`> ../outside.txt`）
        rules.append(Rule(QString(">>?\\s*\\.\\."), QString("越界重定向")));

        return rules;
    }();

    return kRules;
}

} // namespace

bool ShellCommandGuard::isDangerous(const QString &command)
{
    return false == matchReason(command).isEmpty();
}

QString ShellCommandGuard::matchReason(const QString &command)
{
    // 空串与纯空白不命中（边界：模型可能给出空命令，交给参数校验层处理）
    if (true == command.trimmed().isEmpty())
    {
        return QString();
    }

    const QVector<Rule> &rules = dangerousRules();
    for (const Rule &rule : rules)
    {
        // 逐条规则匹配，首个命中即返回类别（顺序即 03 §5.5.3 的类别顺序）
        if (true == rule.regex.match(command).hasMatch())
        {
            return rule.category;
        }
    }
    return QString();
}

} // namespace axon
