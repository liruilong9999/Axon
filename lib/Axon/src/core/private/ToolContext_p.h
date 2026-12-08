/**
 * @file   ToolContext_p.h
 * @brief  ToolContext 的私有实现（阶段 2 仅占位，阶段 4 由执行器接入）。
 *
 * 设计依据：docs/design_zh.md §3.4、03 分册 §3.1、01 分册 §5.3。
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 */
#ifndef AXON_TOOLCONTEXT_P_H
#define AXON_TOOLCONTEXT_P_H

#include <QtCore/QString>

namespace axon {

/**
 * @brief ToolContext 的私有实现：字段由核心域/工具执行器在阶段 4 填充。
 */
class ToolContextPrivate
{
public:
    /// 构造（字段用默认值，阶段 2 不赋值）
    ToolContextPrivate() = default;

    /// 析构
    ~ToolContextPrivate() = default;

    // TODO(阶段 4)：取消标志改为 QAtomicInt，支持跨线程置位与工具线程轮询
    bool m_cancelRequested = false;  ///< 协作式取消标志（阶段 4 改为原子类型）
    QString m_workspaceRoot;         ///< 围栏根目录（绝对路径、已规范化；未配置为空）
    QString m_callId;                ///< 本次调用 ID
    QString m_requestId;             ///< 所属请求 ID
};

} // namespace axon

#endif // AXON_TOOLCONTEXT_P_H
