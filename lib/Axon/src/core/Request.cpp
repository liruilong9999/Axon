/**
 * @file   Request.cpp
 * @brief  Request 与 RequestPrivate 的构造/析构桩（阶段 2 接口骨架，不实现业务）。
 *
 * 当前仅完成 pimpl 装配：构造时创建私有实现，析构时按 QScopedPointer 释放。
 * 阶段 4 在此实现：状态机与单一终态收口、cancel、合并节流、取消兜底定时器，
 * 以及终态后的 deleteLater()。改动本文件属于高风险区（AGENTS.md §4），须补测试。
 */
#include <Axon/Request.h>

#include "private/Request_p.h"

namespace axon {

// TODO(阶段 4)：实现状态机与单一终态收口、cancel、合并节流、取消兜底定时器，
// 以及终态后的 deleteLater()；改动前须按 AGENTS.md §4 先评审并补 A-01～A-17 用例。

// 构造：阶段 2 只装配 pimpl 指针，不创建状态机/定时器（留阶段 4）
Request::Request(QObject *parent)
    : QObject(parent)
    , d_ptr(new RequestPrivate(this))
{
}

// 析构：QScopedPointer 需要完整类型，故必须在 .cpp 定义（R-13）
Request::~Request() = default;

// 私有实现构造：仅保存公开对象指针
RequestPrivate::RequestPrivate(Request *qPtr)
    : q_ptr(qPtr)
{
}

// 私有实现析构：阶段 4 增加定时器、连接与在途状态清理
RequestPrivate::~RequestPrivate() = default;

} // namespace axon
