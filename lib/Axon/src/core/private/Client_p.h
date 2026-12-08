/**
 * @file   Client_p.h
 * @brief  Client 的私有实现（impl）声明（阶段 2 仅占位，阶段 4 补齐业务字段）。
 *
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 * 命名遵循 R-13：私有头统一后缀 `_p.h`。
 */
#ifndef AXON_CLIENT_P_H
#define AXON_CLIENT_P_H

#include <Axon/Client.h>

namespace axon {

/*!
 * @brief Client 的私有实现：阶段 2 只保留公开对象指针。
 *
 * 线程：非 QObject，无独立线程亲和；所有访问都发生在 Client 线程。
 * 生命周期：由 Client 独占持有（QScopedPointer），析构在 src/core/Client.cpp 定义。
 */
class ClientPrivate
{
public:
    Q_DECLARE_PUBLIC(Client)

    /*!
     * @brief 构造私有实现。
     * @param[in] qPtr 对应的公开对象（非拥有）。
     */
    explicit ClientPrivate(Client *qPtr);

    /// 析构（在 .cpp 定义；阶段 4 增加取消与线程池有界等待）
    ~ClientPrivate();

private:
    Q_DISABLE_COPY(ClientPrivate)

    Client *const q_ptr;  ///< 公开对象（非拥有；q_func() 由 Q_DECLARE_PUBLIC 生成）

    // TODO(阶段 4)：内置 provider/transport、QThreadPool、ToolRegistry、
    // 配置快照、取消与超时状态等私有成员。
};

} // namespace axon

#endif // AXON_CLIENT_P_H
