/**
 * @file   ContextCompactor.h
 * @brief  上下文压缩策略（私有组件）：`drop-oldest` 的触发判定与消息裁剪。
 *
 * 设计依据：docs/design_zh.md §6.2/§12.2（Q-2）、03 分册 §6.2（`context` 字段）、
 *           02 分册 §9.2（否决"库内本地 token 计数"）。
 *
 * 为什么是"估算"而不是"精确计数"：Qt5 侧没有服务端 tokenizer，02 分册 §9.2 明确
 * 否决在库内做精确 token 计数（偏差 + 依赖体积都不划算）。因此：
 * - `usage` 只用服务端返回值（不估算，见 `Response::usage`）；
 * - 压缩触发用**字符数粗估**（见 `estimateTokens()`），宁可早触发也不丢字段。
 *
 * 一期只支持 `drop-oldest`（03 §6.2）：保留最近 `keepRecentMessages` 条消息与
 * 全部 system 提示词，其余从最旧开始丢弃；裁剪后不会留下"孤儿" tool 消息。
 *
 * 线程与 I/O：纯值计算，无 I/O、无全局状态，可在任意线程调用（当前只在 Client 线程用）。
 *
 * 本文件是私有头（`src/core/`），不进安装包、不被公开头包含。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#ifndef AXON_CORE_CONTEXTCOMPACTOR_H
#define AXON_CORE_CONTEXTCOMPACTOR_H

#include <QtCore/QList>

#include <Axon/Config.h>
#include <Axon/Types.h>

namespace axon {

/**
 * @brief 上下文压缩器：只做"判定 + 裁剪"，不做 I/O、不发信号。
 *
 * 用法（`Conversation::buildRequestMessages()` 内部）：
 * @code
 * QList<ChatMessage> messages = history;
 * if (true == ContextCompactor::shouldCompact(messages, config.context)) {
 *     messages = ContextCompactor::compact(messages, config.context);
 * }
 * @endcode
 */
class ContextCompactor
{
public:
    /// 构造（无状态组件，仅提供静态接口；构造函数保留以匹配私有组件惯例）
    ContextCompactor();

    /// 析构
    ~ContextCompactor();

    Q_DISABLE_COPY(ContextCompactor)

    /**
     * @brief 粗估一组消息的 token 数（用于触发判定，不用于 `Response::usage`）。
     *
     * 估算口径：每条消息固定开销 + 正文/思维链/工具参数按字符数折算；
     * 中文按 1 字符 ≈ 0.75 token、其余按 4 字符 ≈ 1 token 的保守上界取整。
     * @param[in] messages 消息列表
     * @return 估算 token 数（>= 0）
     */
    static int estimateTokens(const QList<ChatMessage> &messages);

    /**
     * @brief 是否应触发压缩。
     * @param[in] messages 消息列表
     * @param[in] context  压缩配置（阈值与保留条数）
     * @return true 估算 token 数达到 `compressThresholdTokens`
     */
    static bool shouldCompact(const QList<ChatMessage> &messages, const ContextConfig &context);

    /**
     * @brief 按 `drop-oldest` 裁剪消息。
     *
     * 保留规则：
     * 1. 历史开头的连续 system 消息**始终保留**（系统提示词是行为约束，丢了会改变语义）；
     * 2. 其余消息只保留最近 `keepRecentMessages` 条；
     * 3. 裁剪后若首条非 system 消息是 `Tool` 角色（其配对的 assistant 已被丢弃），
     *    继续丢弃它，避免出现无配对的 tool 消息（02 §6.3 要求配对）。
     *
     * @param[in] messages 原始消息列表
     * @param[in] context  压缩配置
     * @return 裁剪后的新列表；无需裁剪时返回原列表副本
     */
    static QList<ChatMessage> compact(const QList<ChatMessage> &messages,
                                      const ContextConfig &context);

private:
    /**
     * @brief 估算单条消息的 token 数。
     * @param[in] message 消息
     * @return 估算 token 数
     */
    static int estimateMessageTokens(const ChatMessage &message);
};

} // namespace axon

#endif // AXON_CORE_CONTEXTCOMPACTOR_H
