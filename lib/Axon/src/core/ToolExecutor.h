/**
 * @file   ToolExecutor.h
 * @brief  工具执行器（私有组件）：同步执行一次已通过校验与策略的工具调用。
 *
 * 设计依据：03 分册 §3.6（执行器契约，阶段 3 评审 M-02 登记）、§3.1.3/§3.1.4（线程与异常）、
 *           主文档 §11.1（私有文件登记 N-07）、`lib/Tests/tst_tools_shell.cpp` 的
 *           `executorRunsTool` / `executorDeniesDangerousCommand` / `executorKeepsToolErrorCode`
 *           / `executorMapsThrownException`。
 *
 * 职责边界（刻意很窄）：
 * - **只做**：填 `ToolContext`（围栏根 / callId / requestId，通过 `Axon/Tool.h` 的
 *   `friend class ToolExecutor;` 写私有字段）→ 策略拒绝拦截 → 同步调 `Tool::execute()`
 *   → 收口结果与异常（`catch (...)` 兜底为 `ToolExecutionFailed`，工具自己返回的错误码原样保留）；
 * - **不做**：宿主确认（不创建 `ToolApprovalReply`、不调用 `ToolApprovalHandler`、不等待、
 *   不设确认超时）、线程池调度、串行化、日志之外的事件投递。确认与调度属于 Request/Client 层
 *   （03 §3.6、04 §5.5）。`RequireConfirmation` 判定由 Request 层先走 A-16 确认链路，
 *   批准后本执行器按"已获准"直接执行。
 *
 * 线程：`run()` 在工具线程调用；`ToolPolicy` 是值对象（构造后只读），执行器本身不持有可变状态，
 * 可被多个工具线程并发使用。对象生命周期由 Client 私有实现持有。
 *
 * 本文件是私有头（`src/core/`），不进安装包、不被公开头包含（`Axon/Tool.h` 只有前置声明）。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_CORE_TOOLEXECUTOR_H
#define AXON_CORE_TOOLEXECUTOR_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

#include <Axon/Error.h>
#include <Axon/Tool.h>
#include <Axon/ToolPolicy.h>

namespace axon {

/**
 * @brief 单次工具调用的同步执行器（内部组件，不是公开端口）。
 *
 * Request 层（工具线程的 QRunnable）用法：
 * @code
 * ToolContext context;                       // 每次调用一个，生命周期覆盖 execute() 与取消窗口
 * ToolExecutor executor(config.policy);      // 值拷贝策略；可跨线程复用（自身无可变状态）
 * ToolResult result;
 * Error error;
 * const bool ok = executor.run(tool, arguments, &result, &error, &context,
 *                              config.tools.workspaceRoot, requestId, callId);
 * // Client 线程取消在途调用：ToolExecutor::requestCancellation(&context);
 * @endcode
 */
class ToolExecutor
{
public:
    /**
     * @brief 构造执行器。
     * @param[in] policy 配置注入的安全策略（值拷贝，构造后只读）
     */
    explicit ToolExecutor(const ToolPolicy &policy);

    /// 析构（私有组件，在 .cpp 定义）
    ~ToolExecutor();

    Q_DISABLE_COPY(ToolExecutor)

    /**
     * @brief 同步执行一次工具调用。
     *
     * 判定与执行顺序：
     * 1. 出参判空（`result`/`error` 为空 → `InvalidArgument`，不执行）；
     * 2. 取消前置检查：`context->isCancellationRequested()` 为真 → `ToolCancelled`，不执行；
     * 3. 策略判定：`Deny` → `ToolPolicyDenied`，不执行；`RequireConfirmation` 由调用方
     *    （Request 层）先完成确认，本方法按"已获准"继续；
     * 4. 填 `ToolContext` 的 `workspaceRoot`/`callId`/`requestId`（仅 friend 可写）；
     * 5. 调 `tool.execute()`；异常兜底为 `ToolExecutionFailed`，工具错误码原样保留。
     *
     * @param[in]  tool          工具实例（调用方保证其活过本次调用）
     * @param[in]  arguments     已通过 Schema 校验的参数
     * @param[out] result        成功时填充
     * @param[out] error         失败时填充（成功时重置为 `NoError`）
     * @param[in]  context       执行上下文；为 `nullptr` 时内部创建一个（围栏根为空，
     *                           文件/Shell 工具会 fail-closed），供契约测试与无围栏工具使用
     * @param[in]  workspaceRoot 围栏根（写入 ToolContext；仅当 `context` 非空时有意义）
     * @param[in]  requestId     所属请求 ID（日志关联）
     * @param[in]  callId        本次调用 ID（日志关联）
     * @return true 成功；false 失败（`error` 已填）
     * @note 不请求确认、不等待宿主、不创建应答对象；不抛异常。
     */
    bool run(Tool &tool, const QJsonObject &arguments, ToolResult *result, Error *error,
             ToolContext *context = nullptr,
             const QString &workspaceRoot = QString(),
             const QString &requestId = QString(),
             const QString &callId = QString());

    /**
     * @brief 请求取消一次在途调用（可从 Client 线程调用，工具线程轮询该标志）。
     *
     * 为什么放在执行器上：`ToolContext` 的取消标志是私有字段，`ToolExecutor` 是
     * `Axon/Tool.h` 声明的唯一友元；Request 层通过本方法置位，不新增公开 setter
     * （避免宿主误改，03 §3.1）。
     *
     * @param[in,out] context 在途调用使用的上下文；`nullptr` 时忽略
     * @note 取消是协作式的：本方法只置标志，不等待、不杀工具线程。
     */
    static void requestCancellation(ToolContext *context);

private:
    /**
     * @brief `run()` 的实现：策略判定 + 填上下文 + 调 `execute()` + 异常收口。
     * @param[in]  tool      工具实例
     * @param[in]  arguments 参数
     * @param[in]  context   已填好围栏根/调用 ID 的上下文
     * @param[out] result    成功时填充
     * @param[out] error     失败时填充
     * @return true 成功；false 失败
     */
    bool executeTool(Tool &tool, const QJsonObject &arguments, ToolContext &context,
                     ToolResult *result, Error *error);

    ToolPolicy m_policy;  ///< 策略快照（值成员，构造后只读）
};

} // namespace axon

#endif // AXON_CORE_TOOLEXECUTOR_H
