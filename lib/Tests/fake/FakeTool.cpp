/**
 * @file   FakeTool.cpp
 * @brief  测试假件 FakeTool 的实现（仅测试用，不进入库目标）。
 *
 * 设计依据：03 分册 §8.2、主文档 §10.2、04 分册 §8.4（不 sleep）。
 *
 * 说明：Delay / BlockUntilCancelled 两种模式的等待都走 `waitBounded()` ——
 *       `QElapsedTimer` 有界 + `QCoreApplication::processEvents()` 让出时间片，
 *       不使用 `QThread::msleep()`（与 README §1"禁止 sleep"的字面口径一致，
 *       也让取消标志在有事件循环的线程里能被及时观察到）。
 */
#include "FakeTool.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QElapsedTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QThread>

#include <stdexcept>

namespace axon {
namespace testing {

namespace {

/// 单次轮询片时长（毫秒）：够小以快速响应取消，又不会空转吃满 CPU
const int kPollSliceMs = 5;

/// 延迟/阻塞的上限（毫秒）：防止用例写错参数把测试挂死
const int kMaxWaitMs = 60000;

/**
 * @brief 有界轮询：到点或（可选）观察到取消即返回。
 * @param[in]  context         执行上下文（提供协作式取消标志）
 * @param[in]  timeoutMs       最长等待毫秒数
 * @param[in]  stopOnCancel    true 表示观察到取消立即返回
 * @param[out] cancellationObserved 是否观察到取消，可为 nullptr
 * @return true 表示因取消提前返回；false 表示等到了上限
 */
bool waitBounded(const ToolContext &context, int timeoutMs, bool stopOnCancel,
                 bool *cancellationObserved)
{
    int totalMs = timeoutMs;
    if (totalMs < 0)
    {
        totalMs = 0;
    }
    if (totalMs > kMaxWaitMs)
    {
        totalMs = kMaxWaitMs;
    }

    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < totalMs)
    {
        if (true == stopOnCancel && context.isCancellationRequested())
        {
            if (nullptr != cancellationObserved)
            {
                *cancellationObserved = true;
            }
            return true;
        }
        // 让出时间片：处理本线程事件，同时避免忙等
        QCoreApplication::processEvents(QEventLoop::AllEvents, kPollSliceMs);
    }

    if (true == stopOnCancel && context.isCancellationRequested())
    {
        if (nullptr != cancellationObserved)
        {
            *cancellationObserved = true;
        }
        return true;
    }
    return false;
}

} // namespace

FakeTool::FakeTool(const QString &toolName, const QString &description)
    : m_name(toolName)
    , m_description(description)
    , m_resultText(QString("ok"))
    , m_errorText(QString("假工具失败"))
{
}

void FakeTool::setMode(Mode mode)
{
    m_mode = mode;
}

void FakeTool::setDelayMs(int delayMs)
{
    m_delayMs = delayMs;
}

void FakeTool::setResultText(const QString &text)
{
    m_resultText = text;
}

void FakeTool::setResultMeta(const QJsonObject &meta)
{
    m_resultMeta = meta;
}

void FakeTool::setErrorCode(ErrorCode code)
{
    m_errorCode = code;
}

void FakeTool::setErrorText(const QString &message)
{
    m_errorText = message;
}

void FakeTool::setBlockTimeoutMs(int timeoutMs)
{
    m_blockTimeoutMs = timeoutMs;
}

void FakeTool::setParametersSchema(const QJsonObject &schema)
{
    m_schema = schema;
}

QString FakeTool::name() const
{
    return m_name;
}

QString FakeTool::description() const
{
    return m_description;
}

QJsonObject FakeTool::parametersSchema() const
{
    return m_schema;
}

bool FakeTool::execute(const QJsonObject &arguments, ToolContext &context,
                       ToolResult *result, Error *error)
{
    // 记录调用现场：参数、线程、次数（测试据此断言线程亲和、串行化与"拦下不执行"）
    ++m_callCount;
    m_lastArguments = arguments;
    m_pLastThread = QThread::currentThread();

    if (Mode::Succeed == m_mode)
    {
        if (nullptr != result)
        {
            result->text = m_resultText;
            result->meta = m_resultMeta;
        }
        return true;
    }

    if (Mode::Fail == m_mode)
    {
        if (nullptr != error)
        {
            error->code = m_errorCode;
            error->message = m_errorText;
        }
        return false;
    }

    if (Mode::Delay == m_mode)
    {
        // 有界延迟：模拟耗时工具（串行/并发/超时类用例），等待期间不响应取消
        waitBounded(context, m_delayMs, false, nullptr);
        if (nullptr != result)
        {
            result->text = m_resultText;
            result->meta = m_resultMeta;
        }
        return true;
    }

    if (Mode::Throw == m_mode)
    {
        // 故意抛异常：验证执行器边界兜底（Tool.h：异常不得越过 execute()）
        throw std::runtime_error("FakeTool：测试用异常（应由执行器兜底为 ToolExecutionFailed）");
    }

    // BlockUntilCancelled：模拟长任务，周期性检查协作式取消标志；
    // 到达上限仍未被取消则按成功返回，保证用例不挂死
    const bool cancelled = waitBounded(context, m_blockTimeoutMs, true, &m_cancellationObserved);
    if (true == cancelled)
    {
        if (nullptr != error)
        {
            error->code = ErrorCode::ToolCancelled;
            error->message = QString("假工具被取消");
        }
        return false;
    }

    if (nullptr != result)
    {
        result->text = m_resultText;
        result->meta = m_resultMeta;
    }
    return true;
}

int FakeTool::callCount() const
{
    return m_callCount;
}

QJsonObject FakeTool::lastArguments() const
{
    return m_lastArguments;
}

QThread *FakeTool::lastThread() const
{
    return m_pLastThread;
}

bool FakeTool::cancellationObserved() const
{
    return m_cancellationObserved;
}

} // namespace testing
} // namespace axon
