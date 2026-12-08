/**
 * @file   Request_p.h
 * @brief  Request 的私有实现（impl）声明（阶段 2 仅占位，阶段 4 补齐状态机字段）。
 *
 * 本文件位于 src/ 私有目录，不得被公开头包含，也不对外导出。
 * 命名遵循 R-13：私有头统一后缀 `_p.h`。改动本文件属于高风险区，须先评审后修改
 * （AGENTS.md §4“异步生命周期”），并补 A-01～A-17 相关用例。
 */
#ifndef AXON_REQUEST_P_H
#define AXON_REQUEST_P_H

#include <Axon/Request.h>

namespace axon {

/*!
 * @brief Request 的私有实现：阶段 2 只保留公开对象指针。
 *
 * 线程：非 QObject，无独立线程亲和；所有状态变更都必须发生在 Client 线程。
 * 生命周期：由 Request 独占持有（QScopedPointer），析构在 src/core/Request.cpp 定义。
 * 阶段 4 必须在此落实：单一终态收口、迟到事件丢弃、取消兜底与合并节流状态。
 */
class RequestPrivate
{
public:
    Q_DECLARE_PUBLIC(Request)

    /*!
     * @brief 构造私有实现。
     * @param[in] qPtr 对应的公开对象（非拥有）。
     */
    explicit RequestPrivate(Request *qPtr);

    /// 析构（在 .cpp 定义；阶段 4 增加定时器、连接与取消状态清理）
    ~RequestPrivate();

private:
    Q_DISABLE_COPY(RequestPrivate)

    Request *const q_ptr;  ///< 公开对象（非拥有；q_func() 由 Q_DECLARE_PUBLIC 生成）

    // TODO(阶段 4)：状态机（含 Cancelling 过渡）、终态唯一守卫、合并节流缓冲、
    // provider 请求句柄、取消兜底定时器等私有成员。
};

} // namespace axon

#endif // AXON_REQUEST_P_H
