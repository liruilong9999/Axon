/**
 * @file   PathGuard.h
 * @brief  工作目录围栏（workspace jail）：路径规范化 + 前缀校验 + 符号链接拒绝（私有实现）。
 *
 * 设计依据：03 分册 §5.2（围栏与规范化算法）、§8.3 的 T-07/T-08/T-09/T-10/T-35、
 *           主文档 §5.3（安全边界）、§11.1（私有文件登记）。
 *
 * 安全语义（fail-closed）：
 * - 围栏根为空串、不存在、不是目录、或 canonical 路径为空 → `isUsable()==false`；
 *   依赖围栏的工具（file_read / file_write / shell_exec）必须在执行入口返回
 *   `ToolPathInvalid`，绝不退化成"允许任意路径"（03 分册 §5.2 的"空串例外"）；
 * - 入参路径为空串或含 `NUL` → `ToolPathInvalid`；
 * - 先做词法折叠（`QDir::cleanPath`），再做物理解析（`canonicalFilePath`；目标不存在时
 *   取最近的已存在父目录，把剩余路径段拼回去），最后做前缀校验；越界一律
 *   `ToolPathOutsideWorkspace`（符号链接逃逸也在这一步被拦下）；
 * - 写场景额外拒绝：目标本身是符号链接；Windows 下还拒绝 NTFS 备用数据流（路径段含
 *   冒号）、保留设备名（CON/NUL/COM1…）、以空格或点结尾的路径段（03 分册 §5.2 第 6 条）。
 *
 * 残余风险：围栏是**逻辑**围栏，不是操作系统沙箱；校验与打开之间存在极小时间窗
 * （TOCTOU，03 分册 §9.1），本实现用 canonical 路径直接打开以缩小窗口。
 *
 * 线程：构造后只读，可在工具线程与 Client 线程同时使用（成员只读、局部对象不共享）。
 *
 * 本文件是私有头（`src/adapter/tools/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_ADAPTER_TOOLS_PATHGUARD_H
#define AXON_ADAPTER_TOOLS_PATHGUARD_H

#include <QtCore/QString>

namespace axon {

struct Error;  ///< 前置声明：错误值对象定义在公开头 Axon/Error.h

/**
 * @brief 工作目录围栏：把"模型给的路径"解析成一个可安全打开/创建的 canonical 绝对路径。
 *
 * 典型用法（工具实现里）：
 * @code
 * PathGuard guard(m_workspaceRoot);
 * if (false == guard.isUsable())
 * {
 *     // 返回 ToolPathInvalid：围栏未配置时文件/Shell 工具整体不可用
 * }
 * QString canonicalPath;
 * if (false == guard.resolve(inputPath, true, &canonicalPath, error))
 * {
 *     // error 已按 ToolPathInvalid / ToolPathOutsideWorkspace 填好
 * }
 * @endcode
 */
class PathGuard
{
public:
    /**
     * @brief 构造围栏。
     * @param[in] workspaceRoot 围栏根目录（配置里的 `tools.workspaceRoot`）；空串表示未配置
     */
    explicit PathGuard(const QString &workspaceRoot);

    /**
     * @brief 围栏是否可用（可用的充要条件：根非空、绝对路径、存在、是目录、canonical 非空）。
     * @return true 可用；false 不可用（调用方必须据此 fail-closed）
     */
    bool isUsable() const;

    /**
     * @brief 围栏根的 canonical 绝对路径（统一用 `/` 分隔）。
     * @return 可用时非空；不可用时为空串。Shell 工具用它作为子进程工作目录。
     */
    QString rootPath() const;

    /**
     * @brief 解析并校验一个路径。
     *
     * 算法见 03 分册 §5.2：空/NUL → 词法折叠 → 物理解析（不存在时解析最近的已存在父目录）
     * → 前缀校验 → 写场景额外检查。成功时输出**最终 canonical 绝对路径**，调用方应直接用它
     * 打开文件，不要再用原始入参二次拼接（缩小 TOCTOU 窗口）。
     *
     * @param[in]  inputPath     模型给的路径（相对围栏根，或围栏内的绝对路径；可用 `\`）
     * @param[in]  forWrite      true = 写场景（额外拒绝符号链接目标与 Windows 危险路径段）
     * @param[out] canonicalPath 成功时写入 canonical 绝对路径；失败时清空，可为 nullptr
     * @param[out] error         失败原因（`ToolPathInvalid` / `ToolPathOutsideWorkspace`），可为 nullptr
     * @return true 通过校验；false 拒绝（error 已填）
     * @note 本方法不访问网络、不创建文件、不抛异常。
     */
    bool resolve(const QString &inputPath, bool forWrite,
                 QString *canonicalPath, Error *error) const;

private:
    QString m_root;  ///< 围栏根的 canonical 绝对路径（统一 `/` 分隔）；不可用时为空
    bool m_usable;   ///< 围栏是否可用（构造时一次性判定，之后只读）
};

} // namespace axon

#endif // AXON_ADAPTER_TOOLS_PATHGUARD_H
