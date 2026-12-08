/**
 * @file   FakeTool.h
 * @brief  测试假件：可配置成功/失败/延迟/抛异常/阻塞并可观察取消的 Tool 端口实现。
 *
 * 设计依据：03 分册 §8.2（假件清单：FakeTool / RecordingTool 合并为一个可脚本化假件）、
 *           主文档 §10.2（工具用例 T-01～T-32）、04 分册 §8.3（A-12 取消、A-13 串行）。
 *
 * 用途：契约测试（执行器、策略、确认链路、工具循环）不依赖任何真实文件/进程/网络。
 *
 * 线程：execute() 由调用方所在线程直接执行（工具线程或测试线程），与真实 Tool 的线程
 *       契约一致——允许阻塞、不得操作 UI。阻塞/延迟等待使用
 *       `QCoreApplication::processEvents()` + `QElapsedTimer` 的有界轮询，**不使用 sleep**
 *       （README §1 硬约束 2：异步等待不得用 sleep 制造时序）。
 *
 * 命名空间：与 FakeLlmProvider / FakeHttpTransport 统一为 `axon::testing`
 *           （阶段 3 评审 Minor (a)：原来的独立 test 命名空间已废弃）。
 *
 * 本文件**未编译验证**（阶段 3 仓库无 Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_TESTS_FAKE_FAKETOOL_H
#define AXON_TESTS_FAKE_FAKETOOL_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <Axon/Error.h>
#include <Axon/Tool.h>

class QThread;

namespace axon {
namespace testing {

/**
 * @brief 可脚本化的假工具：记录调用次数/参数/线程，支持五种执行模式。
 *
 * 值语义：不可拷贝（继承 Tool 纯虚接口，且记录运行时状态）。
 */
class FakeTool : public Tool
{
public:
    /**
     * @brief 执行模式。
     */
    enum class Mode
    {
        Succeed,            ///< 立即成功，返回预设文本与 meta（默认）
        Fail,               ///< 立即失败，填充预设 ErrorCode 与中文消息
        Delay,              ///< 有界延迟（setDelayMs）后按成功返回，用于"执行耗时/串行"类用例
        Throw,              ///< 抛异常（std::runtime_error），验证执行器的异常兜底（ToolExecutionFailed）
        BlockUntilCancelled ///< 轮询取消标志；被取消时返回 ToolCancelled，到达上限则按成功返回
    };

    /**
     * @brief 构造假工具。
     * @param toolName    工具名（默认 fake_tool）；确认链路用例用 "shell_exec" 触发策略
     * @param description 给模型看的说明（默认中文说明）
     */
    explicit FakeTool(const QString &toolName = QString("fake_tool"),
                      const QString &description = QString("测试用假工具"));

    /// 析构
    ~FakeTool() override = default;

    /**
     * @brief 设置执行模式。
     * @param mode 目标模式
     */
    void setMode(Mode mode);

    /**
     * @brief 设置 Delay 模式的延迟时长。
     * @param delayMs 毫秒（默认 0；范围 0～60000，超出按上限钳制，避免用例挂死）
     */
    void setDelayMs(int delayMs);

    /**
     * @brief 设置成功模式下返回的文本。
     * @param text 返回文本（tool 消息 content 的来源）
     */
    void setResultText(const QString &text);

    /**
     * @brief 设置成功模式下返回的元数据。
     * @param meta 元数据对象（不发给模型）
     */
    void setResultMeta(const QJsonObject &meta);

    /**
     * @brief 设置失败模式下的错误码。
     * @param code 错误码（默认 ToolExecutionFailed）
     */
    void setErrorCode(ErrorCode code);

    /**
     * @brief 设置失败模式下的中文错误消息。
     * @param message 中文短句（默认"假工具失败"）
     */
    void setErrorText(const QString &message);

    /**
     * @brief 设置 BlockUntilCancelled 模式下的最长等待时间，避免用例挂死。
     * @param timeoutMs 毫秒；到点后按成功返回（默认 5000，覆盖普通用例的 5 s 上限）
     */
    void setBlockTimeoutMs(int timeoutMs);

    /**
     * @brief 设置参数 Schema。
     * @param schema JSON Schema 子集（默认无约束对象，表示接受任意参数）；
     *               校验用例（T-05/T-06）把它设成含 required 的 Schema
     */
    void setParametersSchema(const QJsonObject &schema);

    /// @copydoc axon::Tool::name()
    QString name() const override;

    /// @copydoc axon::Tool::description()
    QString description() const override;

    /// @copydoc axon::Tool::parametersSchema()
    QJsonObject parametersSchema() const override;

    /// @copydoc axon::Tool::execute(const QJsonObject &, ToolContext &, ToolResult *, Error *)
    bool execute(const QJsonObject &arguments, ToolContext &context,
                 ToolResult *result, Error *error) override;

    /**
     * @brief 已执行的次数（用于"只执行一次""串行化""拦下不执行"等断言）。
     * @return 调用次数
     */
    int callCount() const;

    /**
     * @brief 最近一次收到的参数。
     * @return 参数对象的副本
     */
    QJsonObject lastArguments() const;

    /**
     * @brief 最近一次执行所在的线程。
     * @return 线程指针；未执行过时为 nullptr
     */
    QThread *lastThread() const;

    /**
     * @brief 阻塞模式下是否观察到取消。
     * @return 观察到取消返回 true
     */
    bool cancellationObserved() const;

private:
    QString m_name;                  ///< 工具名
    QString m_description;           ///< 工具说明
    QJsonObject m_schema;            ///< 参数 Schema
    Mode m_mode = Mode::Succeed;     ///< 执行模式
    int m_delayMs = 0;               ///< Delay 模式延迟（毫秒）
    QString m_resultText;            ///< 成功文本
    QJsonObject m_resultMeta;        ///< 成功元数据
    ErrorCode m_errorCode = ErrorCode::ToolExecutionFailed;  ///< 失败错误码
    QString m_errorText;             ///< 失败中文消息
    int m_blockTimeoutMs = 5000;     ///< 阻塞模式最长等待（毫秒）
    int m_callCount = 0;             ///< 调用次数
    QJsonObject m_lastArguments;     ///< 最近一次参数
    QThread *m_pLastThread = nullptr;///< 最近一次执行线程
    bool m_cancellationObserved = false; ///< 是否观察到取消
};

} // namespace testing
} // namespace axon

#endif // AXON_TESTS_FAKE_FAKETOOL_H
