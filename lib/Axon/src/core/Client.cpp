/**
 * @file   Client.cpp
 * @brief  Client 与 ClientPrivate 的构造/析构桩（阶段 2 接口骨架，不实现业务）。
 *
 * 当前仅完成 pimpl 装配：构造时创建私有实现，析构时按 QScopedPointer 释放。
 * 阶段 4 在此实现：工厂校验与装配、createSession、工具管理、setApiKey、
 * 运行期错误上报，以及析构时的请求取消、工具线程池有界等待与 provider 释放。
 */
#include <Axon/Client.h>

#include "private/Client_p.h"

namespace axon {

// TODO(阶段 4)：实现 create/createWithProvider/createSession/config/工具管理/setApiKey/
// 运行期错误上报，以及析构时的请求取消、线程池有界等待与 provider 释放。

// 构造：阶段 2 只装配 pimpl 指针，不校验配置、不创建 provider（留阶段 4）
Client::Client(QObject *parent)
    : QObject(parent)
    , d_ptr(new ClientPrivate(this))
{
}

// 析构：QScopedPointer 需要完整类型，故必须在 .cpp 定义（R-13）
Client::~Client() = default;

// 私有实现构造：仅保存公开对象指针
ClientPrivate::ClientPrivate(Client *qPtr)
    : q_ptr(qPtr)
{
}

// 私有实现析构：阶段 4 增加取消与有界等待
ClientPrivate::~ClientPrivate() = default;

} // namespace axon
