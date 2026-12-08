/**
 * @file   Tool.h
 * @brief  工具端口与执行相关公开类型：Tool、ToolContext、ToolResult、ToolCallInfo、
 *         ToolApprovalReply、ToolApprovalHandler。
 *
 * 设计依据：docs/design_zh.md §3.4/§5、03 分册 §3.1/§5.5、01 分册 §3.1。
 *
 * 设计约束：
 * - 仅依赖 QtCore，不出现网络/进程/界面类型；
 * - ToolContext 使用 pimpl，构造/析构与访问器实现位于库内 .cpp；
 * - 端口类（Tool/ToolApprovalReply/ToolApprovalHandler）为纯虚接口，虚析构内联；
 * - 工具描述结构 ToolSpec 定义在 Axon/Types.h：值类型、可跨线程按值传递，本头不重复定义；
 * - 内置工具默认全部关闭；围栏为空时文件/Shell 工具不可用（fail-closed）。
 */
#ifndef AXON_TOOL_H
#define AXON_TOOL_H

#include <QtCore/QJsonObject>
#include <QtCore/QMetaType>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

#include <Axon/Export.h>

namespace axon {

struct Error;              ///< 前置声明：错误模型见 Axon/Error.h
class ToolContextPrivate;  ///< 私有实现（impl），定义在库内私有头，不进公开头
class ToolExecutor;        ///< 私有实现：工具执行器（阶段 4），ToolContext 的友元

/**
 * @brief 工具执行结果（成功时由工具填充；失败由执行器填 Error）。
 *
 * 值类型：可拷贝、可默认构造；已 Q_DECLARE_METATYPE，可跨线程按值传递
 * （供 `Request::toolCallFinished` 的队列连接使用）。
 */
struct ToolResult
{
    QString text;      ///< 给模型看的文本结果，回填为 tool 消息的 content
    QJsonObject meta;  ///< 元数据（耗时/字节数/是否截断），不发给模型
};

/**
 * @brief 工具执行上下文：协作式取消标志与只读配置快照。
 *
 * 生命周期与线程：
 * - 由库创建，仅在 Tool::execute() 调用期间有效；工具不得保存其指针；
 * - 不可拷贝；构造、析构与访问器实现均位于库内 .cpp（QScopedPointer 需要完整类型）。
 */
class AXON_EXPORT ToolContext
{
public:
    /// 构造（库内部使用，宿主不应自行创建）
    ToolContext();

    /// 析构在 .cpp 定义（QScopedPointer 需要完整类型，R-13）
    ~ToolContext();

    Q_DISABLE_COPY(ToolContext)

    /**
     * @brief 是否已请求取消（协作式取消）。
     * @return true 表示应尽快退出；false 表示继续执行。
     * @note 工具应在长循环中周期性检查（例如每读 64 KiB 或每 100 ms 一次）。
     */
    bool isCancellationRequested() const;

    /**
     * @brief 工作目录围栏根目录。
     * @return 绝对路径（已规范化）；未配置时返回空串，此时文件/Shell 工具不可用（fail-closed）。
     */
    QString workspaceRoot() const;

    /**
     * @brief 本次工具调用的唯一 ID。
     * @return 非空字符串；与公开信号 toolCallStarted/toolCallFinished 的 callId 一致，用于日志关联。
     */
    QString callId() const;

    /**
     * @brief 所属请求 ID。
     * @return 非空字符串；用于日志关联与请求级取消。
     */
    QString requestId() const;

private:
    /// 阶段 4 的工具执行器负责在调用前填写取消标志/围栏根/调用 ID 等上下文；
    /// 仅开放友元，不新增公开 setter，避免宿主误改（见 03 分册 §3.1）。
    friend class ToolExecutor;

    QScopedPointer<ToolContextPrivate> d_ptr;  ///< 私有实现，字段见 src/core/private/ToolContext_p.h
};

/**
 * @brief 工具端口：宿主实现此接口即可让模型调用自己的功能。
 *
 * 线程：execute() 由库在工具线程调用，允许阻塞，但禁止操作 UI、禁止跨线程碰 QObject；
 * 同一工具实例不会被并发执行（执行器按工具名串行化），实现内部无需加锁。
 *
 * 异常：不得让异常越过 execute() 边界（执行器兜底映射为 ToolExecutionFailed）。
 *
 * 默认状态：内置工具默认全部关闭（默认最小工具集），需宿主显式开启后才会暴露给模型。
 *
 * @note 工具描述值类型 `ToolSpec`（name/description/parameters）定义在 `Axon/Types.h`，
 *       同样是值类型、可跨线程按值传递；本端口用 parametersSchema() 提供等价数据。
 */
class Tool
{
public:
    /// 析构（纯虚接口，允许内联；R-13）
    virtual ~Tool() = default;

    /**
     * @brief 工具名。
     * @return 匹配 [A-Za-z0-9_-]{1,128} 的全局唯一名称；不得使用保留前缀 axon.
     */
    virtual QString name() const = 0;

    /**
     * @brief 给模型看的一句话说明。
     * @return 中文或英文短句；建议写明"做什么"与"何时用"。
     */
    virtual QString description() const = 0;

    /**
     * @brief 参数的 JSON Schema 子集。
     * @return Schema 对象；无参工具也必须返回 {"type":"object","properties":{}}，不得返回空对象。
     */
    virtual QJsonObject parametersSchema() const = 0;

    /**
     * @brief 执行工具（在工具线程调用，允许阻塞）。
     * @param[in]  arguments 已通过 Schema 校验的参数
     * @param[in]  context   执行上下文（取消标志、围栏根等）；不得保存其指针
     * @param[out] result    成功时填充（text 必填）
     * @param[out] error     失败时填充（code 与 message 必填）
     * @return true 表示成功，false 表示失败
     * @note 不得抛异常出界；不得操作 UI；不得发起下一轮模型请求（工具是纯执行器）。
     */
    virtual bool execute(const QJsonObject &arguments, ToolContext &context,
                         ToolResult *result, Error *error) = 0;
};

/// 一次工具调用的只读信息（仅确认场景使用，由库构造并传入 handler）
///
/// 值类型、可拷贝：handler 若需在回调返回后继续使用（如异步弹窗），必须拷贝一份值，
/// 不得保存库传入的引用或指针。
struct ToolCallInfo
{
    QString requestId;      ///< 所属请求 ID
    QString callId;         ///< 本次调用 ID
    QString toolName;       ///< 工具名
    QJsonObject arguments;  ///< 已通过 Schema 校验的参数
    QString reason;         ///< 需要确认的中文原因（如「命中危险命令规则：递归删除」）
};

/**
 * @brief 确认应答对象：由库创建并持有，handler 只借用裸指针。
 *
 * 所有权与释放（R-10）：
 * - 库为每次待确认的调用创建一个实例，仅把裸指针借给 handler；
 * - handler 不得 delete，也不得保存裸指针跨请求；
 * - complete() 只调用一次，可从任意线程调用（库内部回投 Client 线程）；
 * - 在「应答完成 / confirmationTimeoutMs 超时 / 请求被取消」三种情况下，
 *   由库统一 deleteLater() 释放；
 * - 超时或取消之后迟到的 complete() 一律丢弃。
 */
class ToolApprovalReply
{
public:
    /// 析构（纯虚接口，允许内联；R-13）
    virtual ~ToolApprovalReply() = default;

    /**
     * @brief 应答：true 表示允许执行，false 表示拒绝。
     * @param[in] approved 是否允许本次工具调用
     * @note 只调用一次，重复调用被忽略并记 warning。
     */
    virtual void complete(bool approved) = 0;
};

/**
 * @brief 宿主确认通道：由宿主实现并注册到 Client（库不持有所有权）。
 *
 * 线程：只在 Client 线程被调用；实现应尽快返回，真正询问用户后再异步调用
 *       reply->complete()，不得阻塞事件循环、不得弹模态框。
 *
 * fail-closed：未注册 handler（或 handler 为空）时，任何「需确认」的场景一律按拒绝处理。
 * 注册方式：Client::setToolApprovalHandler()。
 */
class ToolApprovalHandler
{
public:
    /// 析构（纯虚接口，允许内联；R-13）
    virtual ~ToolApprovalHandler() = default;

    /**
     * @brief 请求宿主确认一次工具调用。
     * @param[in] call  本次调用的只读信息（含 requestId/callId/toolName/arguments/reason）；
     *                  仅在本次回调期间有效，如需保留请拷贝值
     * @param[in] reply 应答对象；由库创建并持有，不得 delete、不得跨请求保存裸指针
     */
    virtual void requestApproval(const ToolCallInfo &call, ToolApprovalReply *reply) = 0;
};

} // namespace axon

/// 注册 ToolResult 为 Qt 元类型：跨线程信号（toolCallFinished）按值传递需要；
/// qRegisterMetaType() 由 Client 在创建时统一调用（04 分册 §1.6/§2.2）。
Q_DECLARE_METATYPE(axon::ToolResult)

/// 注册 ToolCallInfo 为 Qt 元类型：跨线程信号（toolApprovalRequested）与确认链路按值传递需要。
Q_DECLARE_METATYPE(axon::ToolCallInfo)

#endif // AXON_TOOL_H
