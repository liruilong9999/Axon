/**
 * @file   Session.cpp
 * @brief  Session 与 SessionPrivate 的构造/析构桩（阶段 2 接口骨架，不实现业务）。
 *
 * 当前仅完成 pimpl 装配：构造时创建私有实现，析构时按 QScopedPointer 释放。
 * 阶段 4 在此实现：id/messages/setMessages/appendSystemPrompt/clear/send/cancelAll，
 * 以及删除 Session 时对在途 Request 的取消与清理。
 */
#include <Axon/Session.h>

#include "private/Session_p.h"

namespace axon {

// TODO(阶段 4)：实现 id/messages/setMessages/appendSystemPrompt/clear/send/cancelAll，
// 以及删除 Session 时对在途 Request 的静默取消与清理。

// 构造：阶段 2 只装配 pimpl 指针，不创建消息历史（留阶段 4）
Session::Session(QObject *parent)
    : QObject(parent)
    , d_ptr(new SessionPrivate(this))
{
}

// 析构：QScopedPointer 需要完整类型，故必须在 .cpp 定义（R-13）
Session::~Session() = default;

// 私有实现构造：仅保存公开对象指针
SessionPrivate::SessionPrivate(Session *qPtr)
    : q_ptr(qPtr)
{
}

// 私有实现析构：阶段 4 增加在途 Request 的静默取消与列表清理
SessionPrivate::~SessionPrivate() = default;

} // namespace axon
