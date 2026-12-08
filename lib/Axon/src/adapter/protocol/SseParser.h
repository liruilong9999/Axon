/**
 * @file   SseParser.h
 * @brief  SSE（Server-Sent Events，服务端发送事件）分帧器：纯函数、无 IO、无 Qt 事件依赖。
 *
 * 设计依据：02 分册 §5.1（分帧规则）、§5.2（字节缓冲与 UTF-8 边界）、
 * 主文档 §4.3、04 分册 §4.2、裁决 R-4（单层 1 MiB 上限）。
 *
 * 为什么单独成类：
 * - 跨 TCP 分片、跨 UTF-8 字符、注释/空行/`[DONE]`/坏帧这些坑与"HTTP 从哪来"无关，
 *   拆出来才能用 1 字节切片的用例（P-04）直接打；
 * - 本类**只做字节级分帧**，不做 JSON 解码：`data:` 行拼接后的原始字节交给
 *   `JsonCodec`（保证"只在完整帧上 `fromUtf8`"，不会产生 U+FFFD）。
 *
 * 规则摘要：
 * | 行形态 | 处理 |
 * | --- | --- |
 * | `data: {...}` / `data:{...}` | 去掉 `data:` 与**一个**可选前导空格，累加到当前事件 |
 * | 多条 `data:` 连续 | 用 `\n` 拼接（SSE 规范） |
 * | `data: [DONE]` | 产出 `Kind::Done` 帧，之后的字节一律忽略 |
 * | `:` 开头（`: keep-alive`） | 注释：忽略（字节已计入活跃，适配器据此重置空闲超时） |
 * | 空行 | 帧分隔符：提交当前事件；连续空行不产生空事件 |
 * | `event:` / `id:` / `retry:` / 其它 | v1 一律忽略 |
 * | 未分帧缓冲或单个事件 > 1 MiB | `feed()` 返回 false（调用方 `ParseError` + abort） |
 *
 * 线程：普通值对象，每次请求一个实例，只在适配器所属线程使用（无共享可变状态）。
 */
#ifndef AXON_SSEPARSER_H
#define AXON_SSEPARSER_H

#include <QtCore/QByteArray>
#include <QtCore/QList>

namespace axon {
namespace internal {

/// 单层上限（字节）：未分帧的累积缓冲与单个事件都不得超过它（02 §5.2、R-4）
constexpr int kSseMaxBytes = 1024 * 1024;

/**
 * @brief 一个完整 SSE 事件。
 */
struct SseFrame
{
    /**
     * @brief 事件类型。
     */
    enum class Kind
    {
        Data,  ///< 一条完整数据事件（`data:` 行拼接后的**原始字节**，尚未做 JSON 解码）
        Done   ///< `data: [DONE]` 哨兵：流正常结束
    };

    Kind kind = Kind::Data;  ///< 事件类型；默认 Data
    QByteArray data;         ///< 事件载荷（`Kind::Done` 时为空）
};

/**
 * @brief 字节级 SSE 分帧器（每次请求一个实例）。
 */
class SseParser
{
public:
    /**
     * @brief 构造分帧器。
     * @param maxBytes 单层上限（字节）；`<= 0` 时取 `kSseMaxBytes`
     */
    explicit SseParser(int maxBytes = kSseMaxBytes);

    /**
     * @brief 追加字节并取出已完整的帧。
     * @param bytes  本次新增的原始字节（可任意分片，含空块；可切在 UTF-8 字符或 `data:` 中间）
     * @param pFrames 输出：追加本次新产生的帧；为空时丢弃（只做缓冲与校验）
     * @return true 正常；false 表示超过单层上限（调用方必须 `ParseError` + abort）
     * @note 本函数不抛异常；收到 `[DONE]` 后继续 `feed()` 直接返回 true（不再产生帧）。
     */
    bool feed(const QByteArray &bytes, QList<SseFrame> *pFrames);

    /**
     * @brief 是否已收到 `[DONE]`。
     * @return true 表示流按规范正常结束
     */
    bool isDone() const;

    /**
     * @brief 当前未分帧缓冲的字节数（诊断用；不用于业务判定）。
     * @return 字节数
     */
    int bufferedBytes() const;

    /// 重置状态（换请求复用一个实例时调用；正常用法是每请求新建）
    void reset();

private:
    /**
     * @brief 处理一行（不含换行符）。
     * @param line   一行原始字节（已去掉尾部 `\r`）
     * @param pFrames 输出帧列表
     * @return true 正常；false 表示单事件超限
     */
    bool processLine(const QByteArray &line, QList<SseFrame> *pFrames);

    /**
     * @brief 提交当前事件（空事件不产生帧）。
     * @param pFrames 输出帧列表
     * @return 恒为 true（保留返回值便于调用点统一写法）
     */
    bool commitEvent(QList<SseFrame> *pFrames);

    QByteArray m_buffer;     ///< 未分帧字节缓冲（只按 `\n` 切分，绝不对半字符解码）
    QByteArray m_eventData;  ///< 当前事件的 `data:` 累积（多行以 `\n` 拼接）
    int m_maxBytes;          ///< 单层上限（字节）
    bool m_done;             ///< 是否已收到 `[DONE]`
};

} // namespace internal
} // namespace axon

#endif // AXON_SSEPARSER_H
