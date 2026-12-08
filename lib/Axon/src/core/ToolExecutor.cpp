/**
 * @file   ToolExecutor.cpp
 * @brief  工具执行器的实现（策略拒绝拦截 + 上下文填充 + 异常收口）。
 *
 * 设计依据：03 分册 §3.6、§3.1.3/§3.1.4；`lib/Tests/tst_tools_shell.cpp` 的四个 executor 用例。
 *
 * 与测试用例的对应关系：
 * - `executorRunsTool`：默认策略放行 → 同步执行一次，`result.text` 透传；
 * - `executorDeniesDangerousCommand`：默认 Deny 档 + `rm -rf` → `ToolPolicyDenied`，工具未执行；
 * - `executorKeepsToolErrorCode`：工具返回 false → 错误码/消息原样保留（不改写）；
 * - `executorMapsThrownException`：工具抛异常 → 兜底为 `ToolExecutionFailed`（不越过边界）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "ToolExecutor.h"

#include <exception>

#include "internal/ToolPolicyImpl.h"
#include "internal/AxonLog.h"
#include "private/ToolContext_p.h"

namespace axon {

namespace {

/**
 * @brief 统一的失败收口：填 Error 并返回 false。
 * @param[out] error   错误出参（调用方已判空）
 * @param[in]  code    错误码
 * @param[in]  message 中文短句（可直接展示给模型）
 * @param[in]  detail  诊断细节（只进日志），可为空
 * @return 恒为 false
 */
bool failExecution(Error *error, ErrorCode code, const QString &message,
                   const QString &detail = QString())
{
    *error = Error();
    error->code = code;
    error->message = message;
    error->detail = detail;
    return false;
}

} // namespace

ToolExecutor::ToolExecutor(const ToolPolicy &policy)
    : m_policy(policy)
{
}

ToolExecutor::~ToolExecutor() = default;

void ToolExecutor::requestCancellation(ToolContext *context)
{
    if (nullptr == context)
    {
        return;
    }
    // 仅友元可写私有取消标志（QAtomicInt 提供 operator=(int)）：工具线程只读、
    // Client 线程写，跨线程安全（04 分册 §5.4）。
    context->d_ptr->m_cancelRequested = true;
}

bool ToolExecutor::run(Tool &tool, const QJsonObject &arguments, ToolResult *result, Error *error,
                       ToolContext *context, const QString &workspaceRoot,
                       const QString &requestId, const QString &callId)
{
    if ((nullptr == result) || (nullptr == error))
    {
        if (nullptr != error)
        {
            *error = Error();
            error->code = ErrorCode::InvalidArgument;
            error->message = QString("工具执行出参为空（内部误用）");
        }
        return false;
    }

    *result = ToolResult();
    *error = Error();

    // 局部上下文：调用方未提供时（契约测试/无围栏工具）用它承载只读快照
    ToolContext localContext;
    ToolContext &effectiveContext = (nullptr == context) ? localContext : *context;

    // 填 ToolContext 的私有字段（Tool.h 的 friend 声明就是为这一步存在的，03 §3.6）
    effectiveContext.d_ptr->m_workspaceRoot = workspaceRoot;
    effectiveContext.d_ptr->m_requestId = requestId;
    effectiveContext.d_ptr->m_callId = callId;

    return executeTool(tool, arguments, effectiveContext, result, error);
}

bool ToolExecutor::executeTool(Tool &tool, const QJsonObject &arguments, ToolContext &context,
                               ToolResult *result, Error *error)
{
    internal::AxonLog log(LogLevel::Info);

    try
    {
        const QString toolName = tool.name();

        // 1) 取消前置检查：未开始的调用直接回填 ToolCancelled，不进工具实现（03 §7.6）
        if (true == context.isCancellationRequested())
        {
            return failExecution(error, ErrorCode::ToolCancelled, QString("工具执行已取消"));
        }

        // 2) 策略判定：只拦拒绝；RequireConfirmation 已由 Request 层先完成确认（03 §3.6）
        const ToolPolicyImpl policyImpl(m_policy);
        const PolicyDecision decision = policyImpl.evaluate(toolName, arguments);
        if (PolicyDecision::Deny == decision)
        {
            log.warning(QString("axon.tool"),
                        QString("策略拒绝工具调用：%1").arg(toolName));
            return failExecution(error, ErrorCode::ToolPolicyDenied,
                                 QString("策略拒绝执行该工具调用（危险命令或不在白名单内）"));
        }

        // 3) 同步执行：异常不得越过执行器边界（Tool.h 的契约，03 §3.1.4）
        ToolResult localResult;
        Error localError;
        const bool succeeded = tool.execute(arguments, context, &localResult, &localError);

        if (false == succeeded)
        {
            // 工具自己给的错误码原样保留（executorKeepsToolErrorCode）；
            // 工具没给错误码/消息时补一条兜底，保证 Error 契约（code 与 message 必填）
            *error = localError;
            if (ErrorCode::NoError == error->code)
            {
                error->code = ErrorCode::ToolExecutionFailed;
            }
            if (true == error->message.isEmpty())
            {
                error->message = QString("工具执行失败（工具未提供错误消息）");
            }
            return false;
        }

        *result = localResult;
        return true;
    }
    catch (const std::exception &exception)
    {
        // 兜底：工具实现抛出的标准异常 → ToolExecutionFailed（日志带 what()，不回填模型）
        log.critical(QString("axon.tool"),
                     QString("工具执行抛出异常，已兜底为 ToolExecutionFailed"));
        return failExecution(error, ErrorCode::ToolExecutionFailed,
                             QString("工具执行抛出异常（已兜底）"),
                             QString::fromUtf8(exception.what()));
    }
    catch (...)
    {
        // 兜底：未知异常同样收口，绝不越过公共/内部边界
        log.critical(QString("axon.tool"),
                     QString("工具执行抛出未知异常，已兜底为 ToolExecutionFailed"));
        return failExecution(error, ErrorCode::ToolExecutionFailed,
                             QString("工具执行抛出未知异常（已兜底）"));
    }
}

} // namespace axon
