/**
 * @file   ContextCompactor.cpp
 * @brief  上下文压缩的实现：token 粗估、触发判定与 `drop-oldest` 裁剪。
 *
 * 设计依据：docs/design_zh.md §6.2/§12.2（Q-2）、03 分册 §6.2、02 分册 §9.2。
 *
 * 算法（一期唯一策略 `drop-oldest`）：
 * 1. `estimateTokens()` 用字符数粗估（中文 1 字符 ≈ 1 token，其余 4 字符 ≈ 1 token）；
 * 2. 估算值达到 `compressThresholdTokens` 即触发；
 * 3. `compact()` 保留开头连续 system 消息 + 最近 `keepRecentMessages` 条，
 *    并去掉裁剪后开头无配对的 tool 消息（02 §6.3 的配对要求）。
 *
 * 为什么不做精确计数：Qt5 侧没有服务端 tokenizer，库内自建计数只会带来偏差与维护成本
 * （02 §9.2 已否决）；`Response::usage` 仍只用服务端返回值，不参与压缩判定。
 *
 * 本文件是核心域实现（零 I/O、无全局状态）。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "ContextCompactor.h"

namespace axon {

namespace {

/// 每条消息的固定开销（角色、分隔符等），保守取 4 token
const int kMessageOverheadTokens = 4;

/// 非 CJK 字符折算比例的分母（4 字符 ≈ 1 token）
const int kAsciiCharsPerToken = 4;

/// CJK 字符判定下界（U+2E80 起为 CJK 部首/汉字区，按 1 字符 ≈ 1 token 保守估算）
const ushort kCjkRangeStart = 0x2E80;

} // namespace

ContextCompactor::ContextCompactor()
{
}

ContextCompactor::~ContextCompactor() = default;

int ContextCompactor::estimateTokens(const QList<ChatMessage> &messages)
{
    int total = 0;
    for (int index = 0; index < messages.size(); ++index)
    {
        total += estimateMessageTokens(messages.at(index));
    }
    return total;
}

bool ContextCompactor::shouldCompact(const QList<ChatMessage> &messages, const ContextConfig &context)
{
    // 配置已由 Config::validate() 保证阈值 >= 1024；这里只做触发判定
    return estimateTokens(messages) >= context.compressThresholdTokens;
}

QList<ChatMessage> ContextCompactor::compact(const QList<ChatMessage> &messages,
                                            const ContextConfig &context)
{
    // 1) 历史开头的连续 system 消息始终保留（系统提示词是行为约束，丢了会改变语义）
    int systemCount = 0;
    for (; systemCount < messages.size(); ++systemCount)
    {
        if (MessageRole::System != messages.at(systemCount).role)
        {
            break;
        }
    }

    int keepRecent = context.keepRecentMessages;
    if (keepRecent < 1)
    {
        // 兜底：手工构造的配置可能未走 validate（不静默丢弃全部历史）
        keepRecent = 1;
    }

    if (messages.size() <= (systemCount + keepRecent))
    {
        // 无需裁剪：保留 system 头 + 全部剩余消息
        return messages;
    }

    // 2) system 头 + 最近 keepRecent 条（从最旧开始丢弃）
    QList<ChatMessage> kept;
    for (int index = 0; index < systemCount; ++index)
    {
        kept.append(messages.at(index));
    }
    const int tailStart = messages.size() - keepRecent;
    for (int index = tailStart; index < messages.size(); ++index)
    {
        kept.append(messages.at(index));
    }

    // 3) 去掉开头无配对的 tool 消息：其 assistant 消息已被裁掉，发给服务端会违反配对要求
    while (kept.size() > systemCount)
    {
        if (MessageRole::Tool != kept.at(systemCount).role)
        {
            break;
        }
        kept.removeAt(systemCount);
    }

    return kept;
}

int ContextCompactor::estimateMessageTokens(const ChatMessage &message)
{
    // 参与估算的文本：正文 + 思维链 + 工具调用（名字与参数原文）
    QString text = message.content + message.reasoningContent;
    for (int index = 0; index < message.toolCalls.size(); ++index)
    {
        const ToolCall &call = message.toolCalls.at(index);
        text += call.name;
        text += call.argumentsJson;
    }

    int cjkCount = 0;
    int otherCount = 0;
    for (int index = 0; index < text.size(); ++index)
    {
        if (text.at(index).unicode() >= kCjkRangeStart)
        {
            ++cjkCount;
        }
        else
        {
            ++otherCount;
        }
    }

    // 非 CJK 向上取整到 token 数，避免短消息估成 0
    const int asciiTokens = (otherCount + kAsciiCharsPerToken - 1) / kAsciiCharsPerToken;
    return kMessageOverheadTokens + cjkCount + asciiTokens;
}

} // namespace axon
