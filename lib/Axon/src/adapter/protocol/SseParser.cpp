/**
 * @file   SseParser.cpp
 * @brief  `SseParser` 实现：只在 `\n` 处切行，只在完整帧上解码（02 分册 §5.2）。
 *
 * 关键点：
 * 1. 缓冲永远是 `QByteArray`：UTF-8 多字节字符不会包含 `0x0A`，因此"按行切分后解码"
 *    天然不会截断半个汉字（P-04 用 1 字节切片锁死这一点）。
 * 2. 每次 `feed()` 先追加、后检查上限：先判缓冲，再逐行处理，事件累积另判一次（R-4 单层 1 MiB）。
 * 3. 连续空行、注释行、`event:`/`id:`/`retry:` 都不产生事件，也不改变帧数据。
 *
 * 未编译验证（仓库无 C++/Qt 套件）。
 */
#include "SseParser.h"

namespace axon {
namespace internal {

namespace {

/// `data:` 前缀（SSE 字段名 + 冒号）
const char kDataPrefix[] = "data:";
/// `[DONE]` 哨兵
const char kDoneMarker[] = "[DONE]";

} // namespace

SseParser::SseParser(int maxBytes)
    : m_maxBytes((0 < maxBytes) ? maxBytes : kSseMaxBytes)
    , m_done(false)
{
}

bool SseParser::feed(const QByteArray &bytes, QList<SseFrame> *pFrames)
{
    QList<SseFrame> localFrames;  ///< `pFrames == nullptr` 时的丢弃目标（仍做上限校验）
    QList<SseFrame> &frames = (nullptr != pFrames) ? *pFrames : localFrames;

    // 已收尾：后续字节（含尾部空行）一律忽略，不再产生帧
    if (true == m_done) {
        return true;
    }
    if (false == bytes.isEmpty()) {
        m_buffer.append(bytes);
    }

    // 未分帧缓冲上限：超过即判失败（P-19 场景 B：没有任何换行的超大块）
    if (m_buffer.size() > m_maxBytes) {
        return false;
    }

    int lineStart = 0;  ///< 本次待处理行的起始下标
    while (true) {
        const int newlineIndex = m_buffer.indexOf('\n', lineStart);
        if (0 > newlineIndex) {
            break;
        }
        QByteArray line = m_buffer.mid(lineStart, newlineIndex - lineStart);
        lineStart = newlineIndex + 1;
        // 兼容 CRLF：只有行尾的 \r 属于换行序列，删掉后才是行内容
        if (0 < line.size() && '\r' == line.at(line.size() - 1)) {
            line.chop(1);
        }
        if (false == processLine(line, frames)) {
            return false;
        }
        // 收到 [DONE]：剩余字节属于流尾噪声，丢弃（不再产生帧）
        if (true == m_done) {
            break;
        }
    }

    // 已处理的前缀出队；剩余半行留到下次
    if (0 < lineStart) {
        m_buffer.remove(0, lineStart);
    }
    // 单个未分帧行仍可能超限（无换行的长行）
    if (m_buffer.size() > m_maxBytes) {
        return false;
    }
    return true;
}

bool SseParser::isDone() const
{
    return m_done;
}

int SseParser::bufferedBytes() const
{
    return m_buffer.size();
}

void SseParser::reset()
{
    m_buffer.clear();
    m_eventData.clear();
    m_done = false;
}

bool SseParser::processLine(const QByteArray &line, QList<SseFrame> *pFrames)
{
    // 空行 = 帧分隔符：提交当前事件（连续空行不会产生空事件）
    if (true == line.isEmpty()) {
        return commitEvent(pFrames);
    }
    // 注释行（`: keep-alive` 等）：忽略；字节活跃由调用方按"收到任意字节"重置空闲超时
    if (0 < line.size() && ':' == line.at(0)) {
        return true;
    }
    // data 行：去掉 `data:` 与一个可选前导空格，累加到当前事件
    if (true == line.startsWith(kDataPrefix)) {
        QByteArray payload = line.mid(static_cast<int>(sizeof(kDataPrefix)) - 1);
        if (0 < payload.size() && ' ' == payload.at(0)) {
            payload.remove(0, 1);
        }
        // 多条 data: 按 SSE 规范用 \n 拼接
        if (false == m_eventData.isEmpty()) {
            m_eventData.append('\n');
        }
        m_eventData.append(payload);
        // 单事件上限（多行 data 累积也可能超限；P-19 场景 A 的第一道闸在缓冲检查）
        if (m_eventData.size() > m_maxBytes) {
            return false;
        }
        return true;
    }
    // event: / id: / retry: / 无字段名的其它行：v1 不建模，忽略（02 §5.1）
    return true;
}

bool SseParser::commitEvent(QList<SseFrame> *pFrames)
{
    const QByteArray data = m_eventData;
    m_eventData.clear();

    // 空事件（无任何 data 行）不产生帧
    if (true == data.isEmpty()) {
        return true;
    }

    SseFrame frame;
    // `[DONE]` 允许带尾部空白（个别网关会多一个空格）
    if (data.trimmed() == QByteArray(kDoneMarker)) {
        frame.kind = SseFrame::Kind::Done;
        m_done = true;
    } else {
        frame.kind = SseFrame::Kind::Data;
        frame.data = data;
    }
    pFrames->append(frame);
    return true;
}

} // namespace internal
} // namespace axon
