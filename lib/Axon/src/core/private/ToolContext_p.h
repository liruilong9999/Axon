/**
 * @file   ToolContext_p.h
 * @brief  ToolContext 的私有实现（领域核心持有；执行器在调用前填充只读字段）。
 *
 * 设计依据：docs/design_zh.md §3.4、03 分册 §3.1、04 分册 §5.4、01 分册 §5.3。
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 *
 * 线程规则（04 分册 §5.4）：
 * - **取消标志是 `QAtomicInt`**：Client 线程写（`ToolExecutor::requestCancellation`），
 *   工具线程只读（`isCancellationRequested()`），跨线程安全；
 * - 其余字段（围栏根/调用 ID/请求 ID）在工具线程启动前写入，之后只读，不跨线程修改。
 */
#ifndef AXON_TOOLCONTEXT_P_H
#define AXON_TOOLCONTEXT_P_H

#include <QtCore/QAtomicInt>
#include <QtCore/QString>

namespace axon {

/**
 * @brief ToolContext 的私有实现：字段由核心域/工具执行器填充。
 */
class ToolContextPrivate
{
public:
    /// 构造（字段用默认值）
    ToolContextPrivate() = default;

    /// 析构
    ~ToolContextPrivate() = default;

    Q_DISABLE_COPY(ToolContextPrivate)

    QAtomicInt m_cancelRequested = 0;  ///< 协作式取消标志（原子；0 = 未取消）
    QString m_workspaceRoot;                       ///< 围栏根目录（绝对路径、已规范化；未配置为空）
    QString m_callId;                              ///< 本次调用 ID
    QString m_requestId;                           ///< 所属请求 ID
};

} // namespace axon

#endif // AXON_TOOLCONTEXT_P_H
