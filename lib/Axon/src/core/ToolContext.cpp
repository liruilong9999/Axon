/**
 * @file   ToolContext.cpp
 * @brief  ToolContext 的构造/析构与访问器桩实现（阶段 2 接口骨架）。
 *
 * 当前仅为骨架：不包含取消置位、围栏计算等业务逻辑；阶段 4 由工具执行器负责
 * 填充 ToolContextPrivate（取消标志改为原子类型、写入围栏根与调用 ID）。
 */
#include <Axon/Tool.h>

#include "private/ToolContext_p.h"

namespace axon {

// 构造：阶段 2 仅创建私有实现，字段留待执行器填充
ToolContext::ToolContext()
    : d_ptr(new ToolContextPrivate())
{
}

// 析构：QScopedPointer 需要完整类型，故必须在 .cpp 定义（R-13）
ToolContext::~ToolContext() = default;

// 查询取消标志：阶段 4 改为原子读取，避免工具线程与 Client 线程竞争
bool ToolContext::isCancellationRequested() const
{
    // TODO(阶段 4)：改为 QAtomicInt::loadAcquire()，并由 Request 取消路径置位
    return d_ptr->m_cancelRequested;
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
