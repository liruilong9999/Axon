/**
 * @file   FileWriteTool.h
 * @brief  内置工具 `file_write`（私有实现）：在围栏内原子写入 UTF-8 文本文件。
 *
 * 设计依据：03 分册 §2.1、§5.2（围栏）、§5.3（大小、编码、QSaveFile 原子写）、
 *           §8.3 的 T-10/T-12/T-13/T-14/T-35/T-36；主文档 §5.1/§5.3。
 *
 * 契约要点：
 * - 参数：`{"path": string, "content": string}`，两者都必填；内容按 UTF-8 原样写，不做换行转换；
 * - 围栏不可用（含空串）→ `ToolPathInvalid`，不创建任何文件（T-36）；
 * - 目标存在且 `allowOverwrite=false`（默认）→ `ToolFileExists`（T-13，写操作不可逆，默认从严）；
 * - 内容超过 `maxBytes` → `ToolFileTooLarge`，目标不创建（T-12）；
 * - 父目录缺失且 `createParentDirs=false` → `ToolIoError`；开启后自动创建（T-35）；
 * - 目标本身是符号链接 → `ToolPathInvalid`（T-10）；
 * - 用 `QSaveFile` 原子写：失败时原文件保持原内容（T-14）；
 * - 工具内不做开关判定：默认全关由 `ToolRegistry`/`ToolPolicy` 层负责（03 §2.3）。
 *
 * 线程：`execute()` 在工具线程调用，允许阻塞；写入前检查协作式取消标志。
 *
 * 本文件是私有头（`src/adapter/tools/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_ADAPTER_TOOLS_FILEWRITETOOL_H
#define AXON_ADAPTER_TOOLS_FILEWRITETOOL_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <Axon/Config.h>
#include <Axon/Tool.h>

namespace axon {

/**
 * @brief `file_write` 内置工具：围栏内 UTF-8 文本写入（覆盖保护 + 原子写 + 大小上限）。
 */
class FileWriteTool : public Tool
{
public:
    /**
     * @brief 构造工具。
     * @param[in] config        `tools.fileWrite` 配置（写上限/覆盖/建父目录）
     * @param[in] workspaceRoot 围栏根目录（空串表示未配置 → 工具不可用）
     */
    FileWriteTool(const ToolsConfig::FileWrite &config, const QString &workspaceRoot);

    /// 析构（纯虚接口，允许内联；R-13）
    ~FileWriteTool() override = default;

    /// @copydoc axon::Tool::name()
    QString name() const override;

    /// @copydoc axon::Tool::description()
    QString description() const override;

    /// @copydoc axon::Tool::parametersSchema()
    QJsonObject parametersSchema() const override;

    /**
     * @brief 写入围栏内的文本文件。
     * @param[in]  arguments `{"path": string, "content": string}`
     * @param[in]  context   执行上下文（围栏根、协作式取消标志）
     * @param[out] result    成功时填 text（写入字节数与新建/覆盖）与 meta（bytes/created）
     * @param[out] error     失败原因（路径/已存在/超限/IO 类错误码）
     * @return true 成功；false 失败
     */
    bool execute(const QJsonObject &arguments, ToolContext &context,
                 ToolResult *result, Error *error) override;

private:
    /**
     * @brief 本次写入的字节数上限（钳到 1024～8 MiB 的合法区间）。
     * @return 字节数上限
     */
    int effectiveMaxBytes() const;

    ToolsConfig::FileWrite m_config;  ///< 配置快照（构造后只读）
    QString m_workspaceRoot;          ///< 围栏根目录（与 ToolContext 的围栏根一致）
};

} // namespace axon

#endif // AXON_ADAPTER_TOOLS_FILEWRITETOOL_H
