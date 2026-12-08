/**
 * @file   ShellExecTool.h
 * @brief  内置工具 `shell_exec`（私有实现）：在围栏内执行一条 shell 命令。
 *
 * 设计依据：03 分册 §2.1、§5.4（命令构造/超时/输出上限/环境变量白名单/工作目录）、
 *           §8.3 的 T-21/T-22/T-23/T-36；主文档 §5.3；04 分册 §5.2。
 *
 * 契约要点：
 * - 参数：`{"command": string, "cwd"?: string}`；**只有单一 command 字符串**，经系统 shell 执行
 *   （Windows `cmd.exe /c`，Unix `/bin/sh -c`），不提供 `program + args` 形态（R-8）；
 * - 围栏不可用（含空串）→ `ToolPathInvalid`，**不启动子进程**（T-36，fail-closed）；
 * - 子进程工作目录固定为围栏根；`cwd` 参数默认不允许，开启后仍需过 `PathGuard`；
 * - 超时（默认 30 s，硬上限 10 min）→ 终止进程树并返回 `ToolTimeout`（T-21）；
 * - stdout/stderr 各按上限截断（超限继续排空管道，避免死锁），`meta.truncated=true`（T-22）；
 * - 环境变量默认不继承宿主，只透传白名单并额外过滤疑似密钥名（T-23、03 §5.4.4）；
 * - **命令成功启动并结束即算执行成功**（含非零退出码），文本必须含"退出码"（T-34）；
 *   启动失败/超时/取消/crash 才返回 false；
 * - 工具内不做开关与危险命令判定：默认全关由 `ToolRegistry`，危险命令由 `ToolPolicy` 层负责。
 *
 * 线程：`execute()` 在工具线程调用；子进程对象在同线程创建与销毁，等待循环用
 * `waitForReadyRead(100)` 有界轮询，**不用信号**（工具线程没有事件循环，03 §7.3）。
 *
 * 进程类（QProcess）只允许出现在本工具的 .cpp 里（04 分册 §1.3 禁止清单）。
 *
 * 本文件是私有头（`src/adapter/tools/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_ADAPTER_TOOLS_SHELLEXECTOOL_H
#define AXON_ADAPTER_TOOLS_SHELLEXECTOOL_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <Axon/Config.h>
#include <Axon/Tool.h>

namespace axon {

/**
 * @brief `shell_exec` 内置工具：围栏内单条命令执行（超时/输出上限/环境变量白名单）。
 */
class ShellExecTool : public Tool
{
public:
    /**
     * @brief 构造工具。
     * @param[in] config        `tools.shell` 配置（超时、输出上限、环境变量策略、cwd 开关）
     * @param[in] workspaceRoot 围栏根目录（空串表示未配置 → 工具不可用）
     */
    ShellExecTool(const ToolsConfig::Shell &config, const QString &workspaceRoot);

    /// 析构（纯虚接口，允许内联；R-13）
    ~ShellExecTool() override = default;

    /// @copydoc axon::Tool::name()
    QString name() const override;

    /// @copydoc axon::Tool::description()
    QString description() const override;

    /// @copydoc axon::Tool::parametersSchema()
    QJsonObject parametersSchema() const override;

    /**
     * @brief 执行一条 shell 命令。
     * @param[in]  arguments `{"command": string, "cwd"?: string}`
     * @param[in]  context   执行上下文（围栏根、协作式取消标志）
     * @param[out] result    成功时填 text（退出码 + stdout + stderr）与 meta（exitCode/truncated/durationMs）
     * @param[out] error     失败原因（路径/超时/取消/启动失败/crash）
     * @return true 命令启动并结束（含非零退出码）；false 未执行或异常终止
     */
    bool execute(const QJsonObject &arguments, ToolContext &context,
                 ToolResult *result, Error *error) override;

private:
    /**
     * @brief 本次执行的超时（毫秒，钳到 1000～600000 的合法区间）。
     * @return 超时毫秒数
     */
    int effectiveTimeoutMs() const;

    /**
     * @brief 每路输出的字节上限（钳到 1024～1 MiB 的合法区间）。
     * @return 上限字节数
     */
    int effectiveMaxOutputBytes() const;

    ToolsConfig::Shell m_config;  ///< 配置快照（构造后只读）
    QString m_workspaceRoot;      ///< 围栏根目录（与 ToolContext 的围栏根一致）
};

} // namespace axon

#endif // AXON_ADAPTER_TOOLS_SHELLEXECTOOL_H
