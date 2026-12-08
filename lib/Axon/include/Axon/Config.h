/**
 * @file   Config.h
 * @brief  库配置值对象：后端、上下文压缩、工具开关与围栏、安全策略、日志。
 *
 * 设计依据：docs/design_zh.md §3.1/§6.2、01 分册 §3.3、03 分册 §6。
 *
 * 归属（03 分册 §6.1）：
 * - **example 侧**负责"配置从哪来"：读文件、读环境变量、把密钥写入值对象再注入。
 * - **库侧**负责"配置是什么"：JSON → 值对象的纯转换、默认值、校验、版本兼容。
 * - 库内**无全局配置、无单例**，不读文件、不读环境变量（AGENTS.md §9 不变量 3）。
 *
 * 用法（配置只在创建时一次性注入，没有 configure 接口）：
 * `Config c = Config::deepSeekDefaults();` → 按需改字段 → `Client::create(c, ...)`。
 * 运行期唯一可变项是密钥（`Client::setApiKey()`）。
 *
 * 本头只依赖 QtCore 与同一套公开头（Error/ProviderConfig/ToolPolicy），无 I/O。
 */
#ifndef AXON_CONFIG_H
#define AXON_CONFIG_H

#include <QtCore/QJsonObject>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <Axon/Error.h>
#include <Axon/Export.h>
#include <Axon/ProviderConfig.h>
#include <Axon/ToolPolicy.h>

namespace axon {

/*!
 * @brief 日志级别（映射到 `axon.*` 分类的过滤阈值，不修改宿主自己的日志规则）。
 *
 * JSON 取值：`debug` / `info` / `warning` / `critical` / `off`（03 分册 §6.2）。
 * 线程：普通枚举，可跨线程按值传递。
 */
enum class LogLevel
{
    Debug,    ///< 调试（含协议细节，默认关闭时不要设为此级）
    Info,     ///< 常规信息（默认）
    Warning,  ///< 告警
    Critical, ///< 严重错误
    Off       ///< 关闭库内日志（不影响宿主自己的日志规则）
};

/*!
 * @brief 上下文压缩（context compaction）参数。
 *
 * 值类型：可拷贝、可跨线程传递。压缩算法归核心域（01/02 分册），本结构只承载字段。
 */
struct ContextConfig
{
    /// 触发压缩的 token 阈值；默认 24576，有效范围 1024～1000000
    int compressThresholdTokens = 24576;

    /// 压缩时保留的最近消息条数；默认 8，有效范围 1～64
    int keepRecentMessages = 8;

    /// 压缩策略；一期只支持 `drop-oldest`（JSON 字符串原样保存）
    QString compressStrategy = QString("drop-oldest");
};

/*!
 * @brief 工具配置：围栏、并发上限、各内置工具开关与上限。
 *
 * 安全语义：所有内置工具**默认关闭**；`workspaceRoot` 为空时文件与 Shell 工具
 * 一律不可用（fail-closed，AGENTS.md §9 不变量 6）。值类型，可跨线程传递。
 *
 * 说明：`OsInfo` / `FileRead` / `FileWrite` / `Shell` 是**字段分组用的嵌套类型**，
 * 不对应新的顶层公开类型；字段全集与默认值见 03 分册 §6.2。
 */
struct ToolsConfig
{
    /// `os_info` 工具配置（只读系统信息，风险最低）
    struct OsInfo
    {
        /// 是否启用；默认 false
        bool enabled = false;

        /// 是否在结果里包含主机名（属于可识别信息，默认不返回）
        bool includeHostName = false;
    };

    /// `file_read` 工具配置
    struct FileRead
    {
        /// 是否启用；默认 false
        bool enabled = false;

        /// 单次读取上限（字节）；默认 262144（256 KiB），有效范围 1024～4194304
        int maxBytes = 262144;
    };

    /// `file_write` 工具配置
    struct FileWrite
    {
        /// 是否启用；默认 false
        bool enabled = false;

        /// 单次写入上限（字节）；默认 1048576（1 MiB），有效范围 1024～8388608
        int maxBytes = 1048576;

        /// 目标文件已存在时是否覆盖；默认 false（存在即失败 ToolFileExists）
        bool allowOverwrite = false;

        /// 是否自动创建父目录；默认 false
        bool createParentDirs = false;
    };

    /// `shell_exec` 工具配置（风险最高，详见 03 分册 §5.4）
    struct Shell
    {
        /// 是否启用；默认 false
        bool enabled = false;

        /// 单次执行超时（毫秒）；默认 30000，有效范围 1000～600000，超时杀进程树
        int timeoutMs = 30000;

        /// stdout / stderr 各自的上限（字节）；默认 65536，有效范围 1024～1048576
        int maxOutputBytes = 65536;

        /// 是否继承宿主环境变量；默认 false（继承会让模型能打印出宿主的密钥）
        bool inheritEnv = false;

        /// `inheritEnv=false` 时透传的变量名白名单（缺失的自动跳过）；
        /// 无论是否在白名单，名字疑似密钥的变量都会被额外过滤（03 分册 §5.4.4）
        QStringList envPassthrough = QStringList()
            << QString("PATH") << QString("SystemRoot") << QString("COMSPEC")
            << QString("PATHEXT") << QString("TEMP") << QString("TMP")
            << QString("HOME") << QString("USERPROFILE") << QString("LANG")
            << QString("LC_ALL") << QString("SHELL");

        /// 是否允许模型在执行参数里指定工作目录（cwd）；默认 false，
        /// 开启后仍需通过围栏路径校验
        bool allowCwdOverride = false;
    };

    /// 围栏根目录（绝对路径，已规范化）；默认空串表示未配置 → 文件/Shell 工具不可用
    QString workspaceRoot = QString("");

    /// 同一轮多个 tool_calls 的并发上限；默认 1（串行），有效范围 1～8
    int maxParallelCalls = 1;

    /// 工具名黑名单，优先级最高（对内置与自定义工具都生效）；默认空
    QStringList disabled;

    /// `os_info` 配置
    OsInfo osInfo;

    /// `file_read` 配置
    FileRead fileRead;

    /// `file_write` 配置
    FileWrite fileWrite;

    /// `shell_exec` 配置
    Shell shell;
};

/*!
 * @brief 日志配置（脱敏开关默认全关）。
 *
 * 值类型：可拷贝、可跨线程传递。
 */
struct LoggingConfig
{
    /// 日志级别；默认 Info，映射到 `axon.*` 分类的过滤阈值
    LogLevel level = LogLevel::Info;

    /// 是否记录工具参数原文；默认 false。开启后也只记前 256 字符并过滤疑似密钥
    bool logToolArguments = false;

    /// 是否记录绝对路径；默认 false（只记围栏内相对路径）
    bool logAbsolutePaths = false;
};

/*!
 * @brief Axon 的全部配置（值对象：可拷贝、可离线构造、无全局状态）。
 *
 * JSON 版本：`fromJson` 读取顶层 `configVersion` 并与库支持版本（当前 1）比对；
 * `>1` 报 `ConfigUnsupportedVersion`，`<1` 接受并警告。`configVersion` 只是
 * **JSON 字段**，值对象不保留它——`toJson()` 固定输出当前支持版本，供诊断与回灌。
 *
 * 密钥：`provider.apiKey` 不进 JSON、不进日志；`toJson()` 把密钥打码为 `***`
 * （R-3/03 分册 §6.5）。`validate()` **不强制**要求密钥非空，以兼容免鉴权的本地网关；
 * 空密钥在首次请求前以 `ConfigMissingApiKey` 本地失败。
 *
 * 默认值与裸构造（重要）：
 * - 裸 `Config{}` 只有**字段默认值**（内置工具全关、超时/阈值取各字段注释里的默认），
 *   **不是 DeepSeek 预设**；它的 `provider.extraBody` 是空对象（不会关闭思考模式）。
 * - DeepSeek 预设只在 `Config::deepSeekDefaults()` 里物化：`baseUrl`/`model`/超时，
 *   以及 `provider.extraBody = {"thinking":{"type":"disabled"}}`（默认关闭思考模式）。
 * - 因此推荐路径恒为"先 `deepSeekDefaults()`，再用 `fromJson()` 或手改字段覆盖"；
 *   手工从 `Config{}` 起步时必须自己补齐预设，否则行为与文档承诺不一致（02 分册 §4.1）。
 *
 * 线程：值对象本身无状态归属；作为 `Config` 一部分在 Client 线程读取。
 */
struct AXON_EXPORT Config
{
    /// 后端与网络参数（类型、baseUrl、模型、超时、重试、扩展头/体）；密钥经 setApiKey 注入。
    /// 注意：本成员的 `extraBody` 默认是**空对象**；`{"thinking":{"type":"disabled"}}`
    /// 只由 `Config::deepSeekDefaults()` 物化，裸 `Config{}` 不带这个预设。
    ProviderConfig provider;

    /// 上下文与压缩阈值
    ContextConfig context;

    /// 工具开关、围栏与限制
    ToolsConfig tools;

    /// 安全策略（危险命令档位、确认开关、工具轮数上限、白名单）
    ToolPolicy policy;

    /// 日志级别与脱敏开关
    LoggingConfig logging;

    /**
     * @brief 生成默认预设（DeepSeek / OpenAI 兼容）的完整配置。
     *
     * 默认值**唯一出处**：baseUrl、模型名、超时、extraBody 等全部在此物化；
     * 厂商改名只改这一处，不改适配器与核心域（02 分册 §4.1）。
     * @return 填好默认值的配置对象（内置工具全部关闭）。
     */
    static Config deepSeekDefaults();

    /**
     * @brief 从 JSON 解析配置（纯函数：不读文件、不读环境变量、不碰网络）。
     * @param[in]  json     配置对象（由 example 从自己的文件读出）。
     * @param[out] out      解析结果；成功时整体写入，失败时不保证内容有效。
     * @param[out] error    失败原因（字段级错误带 `fieldPath`），可为 nullptr。
     * @param[out] warnings 不影响加载的告警（未知字段、稍后注册的工具名等），可为 nullptr。
     * @return true 成功；false 失败并填 `error`（类型/范围/枚举/版本等）。
     * @note **默认基底是 `deepSeekDefaults()`，不是裸 `Config{}`**：先取预设，再用 JSON 里
     *       出现的字段逐项覆盖；JSON 缺失的字段保持预设值（`baseUrl`/`model`/超时/
     *       `extraBody = {"thinking":{"type":"disabled"}}` 等）。因此 `{}` 解析出的配置与
     *       `deepSeekDefaults()` 逐字段相同（默认关闭思考模式等语义由预设决定，
     *       见 `lib/Tests/tst_config.cpp` 的 `fromJson_emptyObject_equalsDeepSeekDefaults`）。
     * @note 未知字段忽略并追加 warning（向前兼容）；类型/范围/枚举错误一律失败，不做静默钳制。
     */
    static bool fromJson(const QJsonObject &json, Config *out,
                         Error *error, QStringList *warnings);

    /**
     * @brief 独立校验（`fromJson` 内部也会调用；手工构造值对象后应再调一次）。
     * @param[out] error    失败原因（字段级错误带 `fieldPath`），可为 nullptr。
     * @param[out] warnings 不影响可用性的告警，可为 nullptr。
     * @return true 合法；false 非法并填 `error`。
     * @note 不强制要求密钥非空（见类注释）；不校验围栏目录是否存在之外的运行时状态。
     */
    bool validate(Error *error, QStringList *warnings) const;

    /**
     * @brief 诊断输出：字段快照（`apiKey` 固定打码为 `***`，未配置时为空串）。
     * @return JSON 对象；含顶层 `configVersion`（当前支持版本），可用于示例展示与回灌排查。
     * @note 不保证字段顺序；不要把输出写进日志之外的持久化位置（密钥虽打码，地址与围栏路径仍是敏感信息）。
     */
    QJsonObject toJson() const;
};

} // namespace axon

#endif // AXON_CONFIG_H
