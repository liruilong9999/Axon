/**
 * @file   Error.cpp
 * @brief  错误值对象（`axon::Error`）的方法实现：`isError()` 与 `toString()`。
 *
 * 设计依据：docs/design_zh.md §3.3/§12.4（R-5）、01 分册 §3.4、02 分册 §7.1、
 *           03 分册 §3.3，以及 `lib/Tests/tst_error.cpp` 的契约。
 *
 * 覆盖用例 ↔ 实现点：
 * - `toString_formatsCodeMessageFieldPath` → 固定格式 `code|message|fieldPath`，枚举打名称；
 * - `toString_doesNotLeakDetail` → **只拼三个字段**，`detail` 不进日志行（可能含 Authorization）；
 * - `toString_prefixForEmptyFieldPath` → `fieldPath` 为空时保留分隔符，`code|message` 前缀稳定；
 * - `isError_reflectsCode` → 仅 `NoError` 表示无错误。
 *
 * 本文件是核心域实现（零 I/O）：不 include 网络/文件/进程头，不读环境变量。
 *
 * 阶段 4 实现，**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <Axon/Error.h>

namespace axon {

namespace {

/**
 * @brief 错误码 → 稳定英文名称（日志与 `toString()` 用）。
 *
 * 为什么要一张表：`Error.h` 明确"枚举数值不对外承诺"，日志与测试都按名称断言；
 * 用 `static_cast<int>` 打印数字会让日志随枚举增删而失去可比性。
 * @param[in] code 错误码
 * @return 与枚举项同名的文本；未知值返回 `Unknown`
 */
QString errorCodeName(ErrorCode code)
{
    switch (code)
    {
    // ---------------------------- 配置 ----------------------------
    case ErrorCode::NoError:
        return QString("NoError");
    case ErrorCode::ConfigUnsupportedVersion:
        return QString("ConfigUnsupportedVersion");
    case ErrorCode::ConfigInvalidType:
        return QString("ConfigInvalidType");
    case ErrorCode::ConfigInvalidValue:
        return QString("ConfigInvalidValue");
    case ErrorCode::ConfigInvalidRange:
        return QString("ConfigInvalidRange");
    case ErrorCode::ConfigMissingKey:
        return QString("ConfigMissingKey");
    case ErrorCode::ConfigInvalidWorkspaceRoot:
        return QString("ConfigInvalidWorkspaceRoot");
    case ErrorCode::ConfigUnknownProvider:
        return QString("ConfigUnknownProvider");
    case ErrorCode::ConfigMissingApiKey:
        return QString("ConfigMissingApiKey");
    case ErrorCode::ConfigInvalid:
        return QString("ConfigInvalid");

    // ------------------------ 鉴权与请求 ------------------------
    case ErrorCode::AuthFailed:
        return QString("AuthFailed");
    case ErrorCode::QuotaExceeded:
        return QString("QuotaExceeded");
    case ErrorCode::BadRequest:
        return QString("BadRequest");
    case ErrorCode::RateLimited:
        return QString("RateLimited");
    case ErrorCode::ServerError:
        return QString("ServerError");

    // ------------------------ 传输与协议 ------------------------
    case ErrorCode::NetworkError:
        return QString("NetworkError");
    case ErrorCode::Timeout:
        return QString("Timeout");
    case ErrorCode::ParseError:
        return QString("ParseError");
    case ErrorCode::StreamInterrupted:
        return QString("StreamInterrupted");
    case ErrorCode::AbnormalFinish:
        return QString("AbnormalFinish");

    // -------------------------- 工具 ----------------------------
    case ErrorCode::ToolNotFound:
        return QString("ToolNotFound");
    case ErrorCode::ToolDisabled:
        return QString("ToolDisabled");
    case ErrorCode::ToolInvalidArguments:
        return QString("ToolInvalidArguments");
    case ErrorCode::ToolPolicyDenied:
        return QString("ToolPolicyDenied");
    case ErrorCode::ToolConfirmationDenied:
        return QString("ToolConfirmationDenied");
    case ErrorCode::ToolConfirmationTimeout:
        return QString("ToolConfirmationTimeout");
    case ErrorCode::ToolPathInvalid:
        return QString("ToolPathInvalid");
    case ErrorCode::ToolPathOutsideWorkspace:
        return QString("ToolPathOutsideWorkspace");
    case ErrorCode::ToolFileNotFound:
        return QString("ToolFileNotFound");
    case ErrorCode::ToolFileExists:
        return QString("ToolFileExists");
    case ErrorCode::ToolFileTooLarge:
        return QString("ToolFileTooLarge");
    case ErrorCode::ToolEncodingUnsupported:
        return QString("ToolEncodingUnsupported");
    case ErrorCode::ToolIoError:
        return QString("ToolIoError");
    case ErrorCode::ToolTimeout:
        return QString("ToolTimeout");
    case ErrorCode::ToolCancelled:
        return QString("ToolCancelled");
    case ErrorCode::ToolExecutionFailed:
        return QString("ToolExecutionFailed");
    case ErrorCode::ToolLoopExceeded:
        return QString("ToolLoopExceeded");
    case ErrorCode::ToolAlreadyRegistered:
        return QString("ToolAlreadyRegistered");
    case ErrorCode::ToolInvalidName:
        return QString("ToolInvalidName");

    // ------------------------ 使用方与内部 ----------------------
    case ErrorCode::InvalidArgument:
        return QString("InvalidArgument");
    case ErrorCode::UnsupportedFeature:
        return QString("UnsupportedFeature");
    case ErrorCode::NotImplemented:
        return QString("NotImplemented");
    case ErrorCode::InternalError:
        return QString("InternalError");
    }

    // 兜底：新增枚举项但忘了补表时仍能输出可定位的文本（不静默）
    return QString("Unknown");
}

} // namespace

bool Error::isError() const
{
    // 只有 NoError 表示"没出错"；其余一律为真实错误（Error.h 的 isError 契约）
    return (ErrorCode::NoError != code);
}

QString Error::toString() const
{
    // 固定三段：code|message|fieldPath。detail 刻意不参与（可能含 Authorization/响应原文）
    return errorCodeName(code) + QString("|") + message + QString("|") + fieldPath;
}

} // namespace axon
