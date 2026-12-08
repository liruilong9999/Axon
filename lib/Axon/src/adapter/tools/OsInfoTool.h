/**
 * @file   OsInfoTool.h
 * @brief  内置工具 `os_info`（私有实现）：返回宿主操作系统名称、版本、CPU 架构等。
 *
 * 设计依据：03 分册 §2.1（内置工具清单与返回字段）、§8.3 的 T-33；
 *           主文档 §5.1；`lib/Tests/tst_approval.cpp` 的 `t33_osInfo_metadataAndResultFields`。
 *
 * 契约要点：
 * - 工具名固定 `os_info`；无参数，`parametersSchema()` 必须是
 *   `{"type":"object","properties":{}}`（不得省略 properties，R-1/03 §3.5）；
 * - 结果 `meta` 至少含 `os` / `version` / `arch` 且 `os`/`arch` 非空；
 * - **默认不返回主机名**（可识别信息）：只有 `tools.osInfo.includeHostName=true` 才加 `hostName`；
 * - 工具内不做开关判定：默认全关由 `ToolRegistry`/`ToolPolicy` 层负责（03 §2.3）。
 *
 * 线程：`execute()` 在工具线程调用；本工具只读 `QSysInfo`/`QDir` 的静态查询，允许阻塞但实际瞬间返回。
 *
 * 本文件是私有头（`src/adapter/tools/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_ADAPTER_TOOLS_OSINFOTOOL_H
#define AXON_ADAPTER_TOOLS_OSINFOTOOL_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <Axon/Config.h>
#include <Axon/Tool.h>

namespace axon {

/**
 * @brief `os_info` 内置工具：把宿主平台信息以可读文本与结构化 meta 返回给模型。
 */
class OsInfoTool : public Tool
{
public:
    /**
     * @brief 构造工具。
     * @param[in] config `tools.osInfo` 配置（当前只有 includeHostName 影响行为）
     */
    explicit OsInfoTool(const ToolsConfig::OsInfo &config);

    /// 析构（纯虚接口，允许内联；R-13）
    ~OsInfoTool() override = default;

    /// @copydoc axon::Tool::name()
    QString name() const override;

    /// @copydoc axon::Tool::description()
    QString description() const override;

    /// @copydoc axon::Tool::parametersSchema()
    QJsonObject parametersSchema() const override;

    /**
     * @brief 采集并返回操作系统信息。
     * @param[in]  arguments 无参（忽略未知字段，03 §3.2 的宽松处理）
     * @param[in]  context   执行上下文（本工具不做长循环，只做入口取消检查）
     * @param[out] result    成功时填 text 与 meta（os/version/arch，可选 hostName）
     * @param[out] error     失败原因（本工具正常情况下不失败）
     * @return true 成功；false 失败（result/error 出参为空等内部误用）
     */
    bool execute(const QJsonObject &arguments, ToolContext &context,
                 ToolResult *result, Error *error) override;

private:
    ToolsConfig::OsInfo m_config;  ///< 配置快照（构造后只读）
};

} // namespace axon

#endif // AXON_ADAPTER_TOOLS_OSINFOTOOL_H
