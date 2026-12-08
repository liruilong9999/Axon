/**
 * @file   Conversation.h
 * @brief  会话历史（私有组件）：消息追加、请求消息组装、压缩入口。
 *
 * 设计依据：docs/design_zh.md §3.5/§6.2、01 分册 §3.2、03 分册 §6.2、
 *           02 分册 §6.3（工具结果回填与下一轮）。
 *
 * 职责边界：
 * - **只保存与组装消息值对象**，不碰网络、不碰文件、不发信号（核心域零 I/O）；
 * - 线程：只在 Client 线程被访问（由 `SessionPrivate` 持有，`Request` 通过指针回写）；
 * - 压缩策略与消息裁剪在 `ContextCompactor`，本类只在组装请求时调用它一次。
 *
 * 与公开 API 的对应：`Session::messages()` / `setMessages()` / `appendSystemPrompt()` /
 * `clear()` 全部转发到本类，保证"历史只有一份真相"。
 *
 * 本文件是私有头（`src/core/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_CORE_CONVERSATION_H
#define AXON_CORE_CONVERSATION_H

#include <QtCore/QList>
#include <QtCore/QString>

#include <Axon/Config.h>
#include <Axon/Types.h>

namespace axon {

/**
 * @brief 一轮对话的消息历史（值语义的容器，非 QObject）。
 *
 * 典型生命周期：
 * 1. `Session::send()` 先追加用户消息；
 * 2. 每轮模型返回后，`Request` 追加 assistant 消息（可能带 `toolCalls`）；
 * 3. 工具结果回到 `Request` 后，按模型返回顺序追加 tool 消息；
 * 4. 发起下一轮请求时用 `buildRequestMessages()` 取历史快照（含压缩）。
 *
 * 取消语义（03 §7.6）：整轮取消时**不**追加 tool 消息，因此 `messages()` 里不会出现
 * 无配对的 tool 角色消息（tst_approval 的 `t25_cancelAll_marksToolCancelled` 依赖此点）。
 */
class Conversation
{
public:
    /// 构造空历史
    Conversation();

    /// 析构
    ~Conversation();

    /**
     * @brief 追加一条用户文本消息。
     * @param[in] text 用户输入（调用方保证非空）
     * @note 空串直接忽略（`Session::send` 已在更外层判定非法参数）。
     */
    void appendUserText(const QString &text);

    /**
     * @brief 追加一条任意角色的消息（`Session::send(ChatMessage)` 与回放用）。
     * @param[in] message 消息值对象
     */
    void appendMessage(const ChatMessage &message);

    /**
     * @brief 追加一条 assistant 消息（含思维链与 toolCalls）。
     * @param[in] content          正文（纯工具调用时可为空）
     * @param[in] reasoningContent 思维链（带 tools 的历史必须回传，02 §4.2）
     * @param[in] toolCalls        本轮模型请求的工具调用（按模型返回顺序）
     */
    void appendAssistant(const QString &content, const QString &reasoningContent,
                         const QList<ToolCall> &toolCalls);

    /**
     * @brief 追加一条工具结果消息（`tool` 角色）。
     * @param[in] toolCallId 对应的调用 ID（必须与 assistant 消息里的 `ToolCall::id` 一致）
     * @param[in] text       回填给模型的文本结果
     * @note 只在回合正常推进时调用；取消路径不追加（03 §7.6）。
     */
    void appendToolResult(const QString &toolCallId, const QString &text);

    /**
     * @brief 历史快照（值拷贝）。
     * @return 消息列表副本
     */
    QList<ChatMessage> messages() const;

    /**
     * @brief 整体替换历史（回放/导入）。
     * @param[in] messages 新消息列表（库做值拷贝）
     */
    void setMessages(const QList<ChatMessage> &messages);

    /**
     * @brief 追加一条 system 提示词。
     * @param[in] text 提示词正文；空串忽略
     */
    void appendSystemPrompt(const QString &text);

    /**
     * @brief 清空历史。
     */
    void clear();

    /**
     * @brief 组装一次请求的消息列表（含上下文压缩）。
     * @param[in]  context 上下文/压缩配置
     * @param[out] pCompacted 是否发生了裁剪，可为 nullptr（供日志与诊断）
     * @return 用于 `ChatRequest::messages` 的消息列表（不受历史后续变化影响）
     * @note 压缩只作用于本次请求快照，**不改动**已保存的历史（宿主仍可取回完整历史）。
     */
    QList<ChatMessage> buildRequestMessages(const ContextConfig &context,
                                            bool *pCompacted = nullptr) const;

private:
    Q_DISABLE_COPY(Conversation)

    QList<ChatMessage> m_messages;  ///< 消息历史（唯一真相；只在 Client 线程读写）
};

} // namespace axon

#endif // AXON_CORE_CONVERSATION_H
