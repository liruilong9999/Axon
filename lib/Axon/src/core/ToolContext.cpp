/**
 * @file   ToolContext.cpp
 * @brief  ToolContext 的构造/析构与访问器实现（取消标志为原子量）。
 *
 * 线程：取消标志用 `QAtomicInt`（Client 线程写、工具线程读，04 分册 §5.4）；
 * 其余字段在工具线程启动前写入后只读。四个访问器均可在任意线程调用。
 */
#include <Axon/Tool.h>

#include "private/ToolContext_p.h"

namespace axon {

// 构造：创建私有实现（字段默认空；围栏根/调用 ID 由执行器在调用前填充）
ToolContext::ToolContext()
    : d_ptr(new ToolContextPrivate())
{
}

// 析构：QScopedPointer 需要完整类型，故必须在 .cpp 定义（R-13）
ToolContext::~ToolContext() = default;

// 查询取消标志：原子读（工具线程轮询，Client 线程由执行器置位）
bool ToolContext::isCancellationRequested() const
{
    return (0 != d_ptr->m_cancelRequested.loadAcquire());
}

// 取围栏根目录：空表示未配置，文件/Shell 工具据此判定不可用（fail-closed）
QString ToolContext::workspaceRoot() const
{
    return d_ptr->m_workspaceRoot;
}

// 取本次调用 ID：与公开信号 toolCallStarted/toolCallFinished 的 callId 一致
QString ToolContext::callId() const
{
    return d_ptr->m_callId;
}

// 取所属请求 ID：用于日志关联与请求级取消
QString ToolContext::requestId() const
{
    return d_ptr->m_requestId;
}

} // namespace axon
