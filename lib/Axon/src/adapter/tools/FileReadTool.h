/**
 * @file   FileReadTool.h
 * @brief  内置工具 `file_read`（私有实现）：读取工作目录围栏内的 UTF-8 文本文件。
 *
 * 设计依据：03 分册 §2.1（内置工具）、§5.2（围栏）、§5.3（大小与编码）、
 *           §8.3 的 T-07/T-11/T-15/T-16/T-26/T-36；主文档 §5.1/§5.3。
 *
 * 契约要点：
 * - 参数：`{"path": string, "maxBytes"?: integer}`；`path` 必填且必须是相对围栏内的路径；
 * - 围栏不可用（含 `workspaceRoot` 为空串）→ `ToolPathInvalid`，不打开任何文件（T-36）；
 * - 越界/符号链接逃逸 → `ToolPathOutsideWorkspace`（T-07/T-09）；
 * - 文件超过上限 → 读取前 N 字节 + 追加中文截断标记，`meta.truncated=true`（T-11）；
 * - 非 UTF-8 → `ToolEncodingUnsupported`，**不猜 GBK**（T-15）；UTF-8 BOM 不进结果文本（T-16）；
 * - 工具内不做开关判定：默认全关由 `ToolRegistry`/`ToolPolicy` 层负责（03 §2.3）；
 * - 日志只记工具名/错误码/相对路径/字节数，**不记**文件内容、密钥与绝对路径（03 §5.7）。
 *
 * 线程：`execute()` 在工具线程调用，允许阻塞；按块读取并在块间检查协作式取消标志。
 *
 * 本文件是私有头（`src/adapter/tools/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_ADAPTER_TOOLS_FILEREADTOOL_H
#define AXON_ADAPTER_TOOLS_FILEREADTOOL_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <Axon/Config.h>
#include <Axon/Tool.h>

namespace axon {

/**
 * @brief `file_read` 内置工具：围栏内 UTF-8 文本读取（超限截断、非法编码拒绝）。
 */
class FileReadTool : public Tool
{
public:
    /**
     * @brief 构造工具。
     * @param[in] config        `tools.fileRead` 配置（读上限默认 256 KiB，配置已由 Config::validate 校验）
     * @param[in] workspaceRoot 围栏根目录（空串表示未配置 → 工具不可用）
     */
    FileReadTool(const ToolsConfig::FileRead &config, const QString &workspaceRoot);

    /// 析构（纯虚接口，允许内联；R-13）
    ~FileReadTool() override = default;

    /// @copydoc axon::Tool::name()
    QString name() const override;

    /// @copydoc axon::Tool::description()
    QString description() const override;

    /// @copydoc axon::Tool::parametersSchema()
    QJsonObject parametersSchema() const override;

    /**
     * @brief 读取围栏内的文本文件。
     * @param[in]  arguments `{"path": string, "maxBytes"?: integer}`
     * @param[in]  context   执行上下文（围栏根、协作式取消标志）
     * @param[out] result    成功时填 text（UTF-8 文本）与 meta（bytes/size/truncated）
     * @param[out] error     失败原因（含路径/编码/IO 类错误码）
     * @return true 成功；false 失败
     */
    bool execute(const QJsonObject &arguments, ToolContext &context,
                 ToolResult *result, Error *error) override;

private:
    /**
     * @brief 本次调用的有效读取上限（配置上限与参数 `maxBytes` 取小，并钳到合法区间）。
     * @param[in] arguments 参数对象
     * @return 字节数上限（≥1024）
     */
    int effectiveMaxBytes(const QJsonObject &arguments) const;

    ToolsConfig::FileRead m_config;  ///< 配置快照（构造后只读）
    QString m_workspaceRoot;         ///< 围栏根目录（与 ToolContext 的围栏根一致）
};

} // namespace axon

#endif // AXON_ADAPTER_TOOLS_FILEREADTOOL_H
