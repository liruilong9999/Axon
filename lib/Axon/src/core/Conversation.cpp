/**
 * @file   Conversation.cpp
 * @brief  会话历史的实现：消息追加、快照与请求消息组装（含压缩调用）。
 *
 * 设计依据：docs/design_zh.md §3.5/§6.2、02 分册 §6.3、03 分册 §6.2/§7.6。
 *
 * 覆盖用例 ↔ 实现点：
 * - `t25_cancelAll_marksToolCancelled` → 取消路径不调用 `appendToolResult()`，
 *   `messages()` 里不会出现无配对的 tool 消息；
 * - `a11_toolEvents_emittedOnClientThread` / `t24_threeToolCalls_pairedInRequestOrder`
 *   → `appendAssistant()` + `appendToolResult()` 的顺序即模型返回顺序，
 *   `buildRequestMessages()` 原样保留该顺序（tool 消息紧跟其 assistant 消息）。
 *
 * 本文件是核心域实现（零 I/O）：不 include 网络/文件/进程头，不读环境变量。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include "Conversation.h"

#include "ContextCompactor.h"

namespace axon {

Conversation::Conversation()
{
}

Conversation::~Conversation() = default;

void Conversation::appendUserText(const QString &text)
{
    if (true == text.isEmpty())
    {
        // 空输入在 Session::send() 已判为非法参数；这里只做兜底（不产生空消息）
        return;
    }

    ChatMessage message;
    message.role = MessageRole::User;
    message.content = text;
    m_messages.append(message);
}

void Conversation::appendMessage(const ChatMessage &message)
{
    m_messages.append(message);
}

void Conversation::appendAssistant(const QString &content, const QString &reasoningContent,
                                   const QList<ToolCall> &toolCalls)
{
    ChatMessage message;
    message.role = MessageRole::Assistant;
    message.content = content;
    // 带 tools 的历史必须回传思维链，否则服务端可能返回 400（02 分册 §4.2 第 3 条）
    message.reasoningContent = reasoningContent;
    message.toolCalls = toolCalls;
    m_messages.append(message);
}

void Conversation::appendToolResult(const QString &toolCallId, const QString &text)
{
    ChatMessage message;
    message.role = MessageRole::Tool;
    message.content = text;
    message.toolCallId = toolCallId;
    m_messages.append(message);
}

QList<ChatMessage> Conversation::messages() const
{
    return m_messages;
}

void Conversation::setMessages(const QList<ChatMessage> &messages)
{
    m_messages = messages;
}

void Conversation::appendSystemPrompt(const QString &text)
{
    if (true == text.isEmpty())
    {
        // 空提示词忽略（Session.h 契约：空串忽略并记 debug 日志，日志在 Session 侧）
        return;
    }

    ChatMessage message;
    message.role = MessageRole::System;
    message.content = text;
    m_messages.append(message);
}

void Conversation::clear()
{
    m_messages.clear();
}

QList<ChatMessage> Conversation::buildRequestMessages(const ContextConfig &context,
                                                      bool *pCompacted) const
{
    if (nullptr != pCompacted)
    {
        *pCompacted = false;
    }

    // 快照：压缩与后续追加互不影响（历史本身始终保留完整版本，供 Session::messages()）
    const QList<ChatMessage> snapshot = m_messages;
    if (false == ContextCompactor::shouldCompact(snapshot, context))
    {
        return snapshot;
    }

    const QList<ChatMessage> compacted = ContextCompactor::compact(snapshot, context);
    if (nullptr != pCompacted)
    {
        *pCompacted = (compacted.size() != snapshot.size());
    }
    return compacted;
}

} // namespace axon
