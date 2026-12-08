/**
 * @file   Error.h
 * @brief  统一错误模型：错误码枚举（ErrorCode）与错误值对象（Error）。
 *
 * 设计依据：docs/design_zh.md §3.3、01 分册 §3.4、02 分册 §7.1、03 分册 §3.3。
 *
 * 规则（01 分册 E1～E6，摘要）：
 * - 错误只有一个载体：`axon::Error`；公共 API 不抛异常、不返回裸字符串错误。
 * - 异常不穿透公共边界：`.cpp` 内 `catch (...)` 收口映射为 `InternalError`。
 * - **取消不是错误**：取消走独立终态 `Request::cancelled()`，不占用错误码。
 * - `message` 已脱敏且可直接展示；`detail` 只进日志；两者都不含密钥与完整响应体。
 * - 枚举数值**不对外承诺**（日志与测试一律打名称，不打数字）。
 *
 * 本头只依赖 QtCore，无 I/O、无全局状态。
 */
#ifndef AXON_ERROR_H
#define AXON_ERROR_H

#include <QtCore/QMetaType>
#include <QtCore/QString>

#include <Axon/Export.h>

namespace axon {

/*!
 * @brief 错误码：由 01 分册统一分配，02/03 只补枚举项、不改本枚举的结构。
 *
 * 分组说明：配置（字段级 + 整体非法）、鉴权与请求（HTTP 状态）、传输与协议、
 * 工具执行、使用方与内部。数值不对外承诺，日志与测试使用名称。
 * 线程：普通枚举，可跨线程按值传递。
 */
enum class ErrorCode
{
    /// 无错误（默认值）；`Error::isError()` 据此判断
    NoError = 0,

    // ------------------------- 配置（字段级，见 03 分册 §6.4） -------------------------
    /// 配置版本高于库支持（`configVersion`），不猜语义，提示升级库
    ConfigUnsupportedVersion,
    /// 字段类型错误（如把数字写进字符串字段）
    ConfigInvalidType,
    /// 字段取值非法（枚举值未知、`baseUrl` 的 scheme 非法等）
    ConfigInvalidValue,
    /// 字段数值越界（超出文档给出的范围，不做静默钳制）
    ConfigInvalidRange,
    /// 必填字段缺失
    ConfigMissingKey,
    /// 围栏根目录（`tools.workspaceRoot`）不存在 / 不是目录 / 不是绝对路径
    ConfigInvalidWorkspaceRoot,
    /// 后端类型（`provider.type`）未知
    ConfigUnknownProvider,
    /// 首次请求前 API Key 为空（本地拦截，不发请求；`message` 带 apiKeyEnv 变量名）
    ConfigMissingApiKey,
    /// 非字段级的整体非法：线程误用（R-7）、消息配对错误、请求体无法组装等
    ConfigInvalid,

    // ------------------------- 鉴权与请求（HTTP 状态，见 02 分册 §7.1） -----------------
    /// 鉴权失败：HTTP 401 / 403，提示检查密钥
    AuthFailed,
    /// 额度不足：HTTP 402，提示余额
    QuotaExceeded,
    /// 请求不合法：HTTP 400 / 413 / 422（含厂商约束，如"思考模式 + required"）
    BadRequest,
    /// 触发限流：HTTP 429，通常带 `retryAfterMs`
    RateLimited,
    /// 服务端错误：HTTP 5xx（含 503 / 504）
    ServerError,

    // ------------------------- 传输与协议（见 02 分册 §7.1） --------------------------
    /// 传输失败：DNS 失败、连接被拒/重置、TLS 握手失败等
    NetworkError,
    /// 超时：连接 / 空闲 / 总时长；`detail` 标注 `connect` / `idle` / `total`
    Timeout,
    /// 解析失败：响应体非法 JSON、结构缺失、未分帧缓冲或单事件超过 1 MiB
    ParseError,
    /// 流中断：未收到 `[DONE]` 且无 `finish_reason` 就结束；`message` 提示以 delta 为准
    StreamInterrupted,
    /// 异常结束：`content_filter` / `insufficient_system_resource` / `aborted`
    AbnormalFinish,

    // ------------------------- 工具执行（见 03 分册 §3.3） ----------------------------
    /// 工具未注册
    ToolNotFound,
    /// 工具被禁用（配置 disabled 或未开启 enabled）
    ToolDisabled,
    /// 工具参数缺失 / 类型错 / 不是合法 JSON（Schema 校验失败）
    ToolInvalidArguments,
    /// 策略拒绝：危险命令规则命中且档位为拒绝，或未获准执行
    ToolPolicyDenied,
    /// 宿主拒绝执行（确认通道返回 false）
    ToolConfirmationDenied,
    /// 宿主确认超时（按拒绝处理，fail-closed）
    ToolConfirmationTimeout,
    /// 路径非法（空、含非法字符、不是相对围栏根的路径等）
    ToolPathInvalid,
    /// 路径越出工作目录围栏（含符号链接逃逸）
    ToolPathOutsideWorkspace,
    /// 目标文件不存在
    ToolFileNotFound,
    /// 目标文件已存在且未允许覆盖
    ToolFileExists,
    /// 文件超出大小上限
    ToolFileTooLarge,
    /// 文件编码不受支持（只处理 UTF-8 文本）
    ToolEncodingUnsupported,
    /// 文件读写失败（底层 errno / 系统提示进 detail）
    ToolIoError,
    /// 工具执行超时（如 shell 超时）
    ToolTimeout,
    /// 工具被取消（协作式取消标志生效）
    ToolCancelled,
    /// 工具执行失败（工具自身返回 false 或抛出的异常被兜底）
    ToolExecutionFailed,
    /// 工具轮数超过上限（`policy.maxToolRounds`，由核心域产生）
    ToolLoopExceeded,
    /// 工具已注册（重名）
    ToolAlreadyRegistered,
    /// 工具名非法（格式 / 长度 / 保留前缀）
    ToolInvalidName,

    // ------------------------- 使用方与内部 -------------------------
    /// 参数内容非法（如函数入参为 nullptr 之外的非法值）；**不用于线程误用**
    InvalidArgument,
    /// 不支持的特性（如请求更早的配置版本迁移）
    UnsupportedFeature,
    /// 尚未实现（阶段 2 骨架里可由桩函数返回）
    NotImplemented,
    /// 内部错误：兜底异常、状态机被破坏等，属于库缺陷，应带日志上报
    InternalError
};

/*!
 * @brief 错误值对象：一次失败的完整描述（可拷贝、可跨线程按值传递）。
 *
 * 字段约定（03 分册 §3.3）：
 * - 工具与配置类错误的 `httpStatus` / `retryAfterMs` / `retryable` 恒为 `0` / `0` / `false`；
 *   三者只由网络/协议路径（02 分册）填写。
 * - `fieldPath` 只由配置/字段级校验填充（如 `tools.shell.timeoutMs`），其余留空。
 */
struct AXON_EXPORT Error
{
    /// 机器可读错误码；默认 `NoError`。枚举数值不对外承诺
    ErrorCode code = ErrorCode::NoError;

    /// 面向人的中文短句（已脱敏，可直接展示或写日志）；回填给模型的就是它
    QString message;

    /// 面向诊断的细节（服务端 error.type、底层系统提示等），已脱敏截断；**只进日志**
    QString detail;

    /// 字段级错误定位，如 `tools.fileRead.maxBytes`；非配置类错误为空
    QString fieldPath;

    /// HTTP 状态码；0 表示未拿到 HTTP 状态（工具/配置/本地拦截错误恒为 0）
    int httpStatus = 0;

    /// 服务端建议的等待毫秒数（Retry-After）；0 表示未给出
    int retryAfterMs = 0;

    /// 是否"值得重试"（由错误码决定，见 02 分册 §7.1）；**不代表库会自动重试**
    bool retryable = false;

    /**
     * @brief 是否为一个真实错误。
     * @return true 表示 `code != NoError`；false 表示未出错。
     */
    bool isError() const;

    /**
     * @brief 生成供日志使用的紧凑字符串。
     * @return 形如 `code|message|fieldPath` 的文本；不含密钥与响应原文。
     */
    QString toString() const;
};

} // namespace axon

/*
 * 注册 Error 的元类型（metatype）。
 *
 * `Error` 会出现在公开信号的参数里（`Request::failed`、`Client::errorOccurred`、
 * `Request::toolCallFinished`）；跨线程队列连接前必须注册，库在 `Client::create`
 * 内统一 `qRegisterMetaType`（幂等），此处声明供使用方自行注册（04 分册 §1.6）。
 */
Q_DECLARE_METATYPE(axon::Error)

#endif // AXON_ERROR_H
