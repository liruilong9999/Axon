/**
 * @file   Config.cpp
 * @brief  配置值对象（`axon::Config`）：DeepSeek 预设、JSON 解析、独立校验与诊断输出。
 *
 * 设计依据：docs/design_zh.md §6.2/§12.4（R-3/R-9）、01 分册 §3.3、03 分册 §6.1～§6.5，
 *           以及 `lib/Tests/tst_config.cpp` 的全部 22 个用例。
 *
 * 职责边界（03 分册 §6.1）：
 * - 本文件只做"JSON → 值对象"的**纯转换**：不读文件、不读环境变量、不碰网络（零 I/O）；
 * - 配置从哪来由 example 侧决定（AGENTS.md §9 不变量 3）；
 * - 类型/范围/枚举错误一律失败并带 `fieldPath`，**不做静默钳制**（03 §6.4）；
 * - 未知字段与未注册的工具名只进 `warnings`（向前兼容）。
 *
 * 覆盖用例 ↔ 实现点（tst_config.cpp）：
 * - `deepSeekDefaults_matchesDocumentedTable` / `bareConfig_isNotDeepSeekPreset`
 *   → `deepSeekDefaults()` 物化全部默认值，裸 `Config{}` 不物化 `extraBody`；
 * - `fromJson_emptyObject_equalsDeepSeekDefaults` → 基底是预设而非裸值对象；
 * - `fromJson_unknownFields_areWarningsNotErrors` / `fromJson_unknownToolNames_areWarningsNotErrors`
 *   → `checkUnknownKeys()` + 内置工具名白名单；
 * - `fromJson_typeError_returnsConfigInvalidType` / `fromJson_rangeError_returnsConfigInvalidRange`
 *   / `fromJson_unknownEnumValue_returnsConfigInvalidValue` / `fromJson_unknownProvider_returnsConfigUnknownProvider`
 *   / `fromJson_badBaseUrl_returnsConfigInvalidValue` → 各 `read*()` 的错误码与 `fieldPath`；
 * - `fromJson_unsupportedVersion_fails` / `fromJson_lowerVersion_isAcceptedWithWarning`
 *   → `kSupportedConfigVersion` 比较；
 * - `fromJson_doesNotReadApiKey` → 密钥键只告警、不写入（R-3）；
 * - `fromJson_extraBody_isApplied` → 预设打底 + 用户顶层键覆盖（R-9）；
 * - `fromJson_nullOutParams_areAllowed` → 所有出参判空；
 * - `validate_*` → `validate()` 的范围/必填/围栏绝对路径；
 * - `toJson_*` → `configVersion` + `provider.toJson()` 的密钥打码。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <Axon/Config.h>

#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>

namespace axon {

namespace {

/// 当前支持的配置 JSON 版本（`configVersion` 只是 JSON 字段，值对象不保留）
const int kSupportedConfigVersion = 1;

/// `provider.type` 的唯一受支持取值（v1 只有 OpenAI 兼容族，02 分册 §4.1）
const char *const kOpenAiCompatibleType = "openai-compatible";

/// 早于当前版本时给出的告警文本（一期没有历史版本需要迁移）
const char *const kLowerVersionWarning = "配置版本低于当前支持版本，已按当前语义加载";

/// 内置工具名（用于 `tools.disabled` / `policy.allowedTools` 的未知名告警）
const char *const kBuiltinToolNames[] = {"os_info", "file_read", "file_write", "shell_exec"};

/**
 * @brief 填一条字段级配置错误（带 `fieldPath`）并返回 false。
 * @param[out] error     错误出参，可为 nullptr
 * @param[in]  code      错误码（类型/范围/枚举/必填）
 * @param[in]  fieldPath 字段路径，如 `tools.shell.timeoutMs`
 * @param[in]  message   中文短句（可直接展示）
 * @return 恒为 false（便于 `return failField(...)`）
 */
bool failField(Error *error, ErrorCode code, const QString &fieldPath, const QString &message)
{
    if (nullptr != error)
    {
        *error = Error();
        error->code = code;
        error->fieldPath = fieldPath;
        error->message = message;
    }
    return false;
}

/**
 * @brief 追加一条不影响加载的告警。
 * @param[out] warnings 告警出参，可为 nullptr
 * @param[in]  text     中文告警文本（含字段路径）
 */
void appendWarning(QStringList *warnings, const QString &text)
{
    if (nullptr != warnings)
    {
        warnings->append(text);
    }
}

/**
 * @brief 清空错误出参（成功路径统一调用，避免残留旧错误）。
 * @param[out] error 错误出参，可为 nullptr
 */
void clearError(Error *error)
{
    if (nullptr != error)
    {
        *error = Error();
    }
}

/**
 * @brief 判断路径是否为绝对路径（不引入 QDir/QFileInfo，核心域零 I/O 守卫要求）。
 *
 * 支持的形态：Unix `/x`、Windows 盘符 `C:\x` / `C:/x`、UNC `\\\\server\\share`、`//server/share`。
 * @param[in] path 待判定的路径
 * @return true 绝对路径；false 相对路径或空串
 */
bool isAbsolutePath(const QString &path)
{
    if (true == path.isEmpty())
    {
        return false;
    }
    const QChar first = path.at(0);
    // Unix 风格（含 Windows 的 /x 写法）
    if ('/' == first)
    {
        return true;
    }
    const QChar backSlash(QLatin1Char('\\'));
    // UNC / 网络路径：\\server\share 或 //server/share
    if (backSlash == first)
    {
        return (path.size() > 1) && (backSlash == path.at(1));
    }
    // Windows 盘符：X:\ 或 X:/
    if (path.size() >= 3)
    {
        if ((QLatin1Char(':') == path.at(1)) && ((backSlash == path.at(2)) || ('/' == path.at(2))))
        {
            return true;
        }
    }
    return false;
}

/**
 * @brief 校验 `provider.baseUrl` 的 scheme 与明文规则（02 分册 §3.4 的字段级口径）。
 *
 * 规则：必须 `https://`；`http://` 仅允许本机（localhost / 127.0.0.1 / ::1 / [::1]），
 * 防止密钥明文发给远端；其余 scheme 一律拒绝。
 * @param[in] baseUrl 原始地址
 * @return true 合法；false 非法（由调用方填 `ConfigInvalidValue`）
 */
bool isValidBaseUrl(const QString &baseUrl)
{
    const QString lower = baseUrl.toLower();
    QString rest;
    if (true == lower.startsWith(QString("https://")))
    {
        rest = lower.mid(8);
        if (true == rest.isEmpty())
        {
            return false;
        }
        return true;
    }
    if (false == lower.startsWith(QString("http://")))
    {
        return false;
    }

    rest = lower.mid(7);
    const int hostEnd = rest.indexOf(QChar('/'));
    const QString hostPort = (-1 == hostEnd) ? rest : rest.left(hostEnd);
    // 去掉端口：IPv6 形如 [::1]:8080，先按右方括号截断
    QString host = hostPort;
    if (true == host.startsWith(QString("[")))
    {
        const int close = host.indexOf(QChar(']'));
        if (-1 == close)
        {
            return false;
        }
        host = host.left(close + 1);
    }
    else
    {
        const int colon = host.indexOf(QChar(':'));
        if (-1 != colon)
        {
            host = host.left(colon);
        }
    }

    return (QString("localhost") == host) || (QString("127.0.0.1") == host)
        || (QString("::1") == host) || (QString("[::1]") == host);
}

/**
 * @brief 工具名是否为内置工具（未知名只告警，不失败，03 §6.4）。
 * @param[in] name 工具名
 * @return true 内置工具名
 */
bool isBuiltinToolName(const QString &name)
{
    const int count = static_cast<int>(sizeof(kBuiltinToolNames) / sizeof(kBuiltinToolNames[0]));
    for (int index = 0; index < count; ++index)
    {
        if (name == QString(kBuiltinToolNames[index]))
        {
            return true;
        }
    }
    return false;
}

/**
 * @brief 检查对象里的未知键并追加告警（向前兼容，03 §6.4）。
 * @param[in]  object    待检查对象
 * @param[in]  knownKeys 已知键集合
 * @param[in]  fieldPath 该层字段路径前缀（空表示顶层）
 * @param[out] warnings  告警出参，可为 nullptr
 */
void checkUnknownKeys(const QJsonObject &object, const QStringList &knownKeys,
                      const QString &fieldPath, QStringList *warnings)
{
    const QStringList keys = object.keys();
    for (int index = 0; index < keys.size(); ++index)
    {
        const QString key = keys.at(index);
        if (true == knownKeys.contains(key))
        {
            continue;
        }
        const QString fullPath = fieldPath.isEmpty() ? key : (fieldPath + QString(".") + key);
        appendWarning(warnings, QString("未知字段已忽略：%1").arg(fullPath));
    }
}

/**
 * @brief 读取布尔字段（缺失时保持既有值）。
 * @param[in]  object    所属对象
 * @param[in]  key       JSON 键
 * @param[in]  fieldPath 完整字段路径（错误定位用）
 * @param[out] out       目标字段
 * @param[out] error     错误出参，可为 nullptr
 * @return true 读取成功或字段缺失；false 类型错误
 */
bool readBool(const QJsonObject &object, const QString &key, const QString &fieldPath,
              bool *out, Error *error)
{
    if (false == object.contains(key))
    {
        return true;
    }
    const QJsonValue value = object.value(key);
    if (false == value.isBool())
    {
        return failField(error, ErrorCode::ConfigInvalidType, fieldPath,
                         QString("%1 必须是布尔值").arg(fieldPath));
    }
    *out = value.toBool();
    return true;
}

/**
 * @brief 读取整数字段（缺失时保持既有值；可带闭区间范围校验）。
 * @param[in]  object    所属对象
 * @param[in]  key       JSON 键
 * @param[in]  fieldPath 完整字段路径
 * @param[in]  minValue  允许的最小值
 * @param[in]  maxValue  允许的最大值
 * @param[out] out       目标字段
 * @param[out] error     错误出参，可为 nullptr
 * @return true 成功/缺失；false 类型或范围错误
 */
bool readInt(const QJsonObject &object, const QString &key, const QString &fieldPath,
             int minValue, int maxValue, int *out, Error *error)
{
    if (false == object.contains(key))
    {
        return true;
    }
    const QJsonValue value = object.value(key);
    if (false == value.isDouble())
    {
        return failField(error, ErrorCode::ConfigInvalidType, fieldPath,
                         QString("%1 必须是整数").arg(fieldPath));
    }
    const double raw = value.toDouble();
    const int number = value.toInt();
    if (raw != static_cast<double>(number))
    {
        return failField(error, ErrorCode::ConfigInvalidType, fieldPath,
                         QString("%1 必须是整数").arg(fieldPath));
    }
    if ((number < minValue) || (number > maxValue))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, fieldPath,
                         QString("%1 超出允许范围 %2～%3（实际 %4）")
                             .arg(fieldPath).arg(minValue).arg(maxValue).arg(number));
    }
    *out = number;
    return true;
}

/**
 * @brief 读取字符串字段（缺失时保持既有值）。
 * @param[in]  object    所属对象
 * @param[in]  key       JSON 键
 * @param[in]  fieldPath 完整字段路径
 * @param[out] out       目标字段
 * @param[out] error     错误出参，可为 nullptr
 * @return true 成功/缺失；false 类型错误
 */
bool readString(const QJsonObject &object, const QString &key, const QString &fieldPath,
                QString *out, Error *error)
{
    if (false == object.contains(key))
    {
        return true;
    }
    const QJsonValue value = object.value(key);
    if (false == value.isString())
    {
        return failField(error, ErrorCode::ConfigInvalidType, fieldPath,
                         QString("%1 必须是字符串").arg(fieldPath));
    }
    *out = value.toString();
    return true;
}

/**
 * @brief 读取字符串数组字段（缺失时保持既有值）。
 * @param[in]  object    所属对象
 * @param[in]  key       JSON 键
 * @param[in]  fieldPath 完整字段路径
 * @param[out] out       目标字段
 * @param[out] error     错误出参，可为 nullptr
 * @return true 成功/缺失；false 类型错误（数组元素非字符串也算）
 */
bool readStringList(const QJsonObject &object, const QString &key, const QString &fieldPath,
                    QStringList *out, Error *error)
{
    if (false == object.contains(key))
    {
        return true;
    }
    const QJsonValue value = object.value(key);
    if (false == value.isArray())
    {
        return failField(error, ErrorCode::ConfigInvalidType, fieldPath,
                         QString("%1 必须是字符串数组").arg(fieldPath));
    }
    const QJsonArray array = value.toArray();
    QStringList parsed;
    for (int index = 0; index < array.size(); ++index)
    {
        if (false == array.at(index).isString())
        {
            return failField(error, ErrorCode::ConfigInvalidType, fieldPath,
                             QString("%1 的元素必须是字符串").arg(fieldPath));
        }
        parsed.append(array.at(index).toString());
    }
    *out = parsed;
    return true;
}

/**
 * @brief 读取嵌套对象字段（缺失表示整段保持默认）。
 * @param[in]  object    所属对象
 * @param[in]  key       JSON 键
 * @param[in]  fieldPath 完整字段路径
 * @param[out] out       子对象
 * @param[out] error     错误出参，可为 nullptr
 * @return true 成功/缺失；false 类型错误
 */
bool readObject(const QJsonObject &object, const QString &key, const QString &fieldPath,
                QJsonObject *out, Error *error)
{
    if (false == object.contains(key))
    {
        return true;
    }
    const QJsonValue value = object.value(key);
    if (false == value.isObject())
    {
        return failField(error, ErrorCode::ConfigInvalidType, fieldPath,
                         QString("%1 必须是对象").arg(fieldPath));
    }
    *out = value.toObject();
    return true;
}

/**
 * @brief 解析 `provider` 段。
 * @param[in]  object    provider 对象
 * @param[out] provider  目标配置
 * @param[out] error     错误出参
 * @param[out] warnings  告警出参
 * @return true 成功；false 字段错误（已填 error）
 */
bool parseProvider(const QJsonObject &object, ProviderConfig *provider,
                   Error *error, QStringList *warnings)
{
    const QString base(QString("provider"));
    checkUnknownKeys(object,
                     QStringList() << QString("type") << QString("baseUrl") << QString("model")
                                   << QString("apiKeyEnv") << QString("cancelFallbackMs")
                                   << QString("requestTimeoutMs") << QString("connectTimeoutMs")
                                   << QString("streamIdleTimeoutMs") << QString("maxRetries")
                                   << QString("retryBackoffMs") << QString("maxRetryBackoffMs")
                                   << QString("extraHeaders") << QString("extraBody")
                                   << QString("apiKey"),
                     base, warnings);

    // 密钥只允许经 setApiKey 注入（R-3）：JSON 里出现时告警并忽略，绝不写入
    if (true == object.contains(QString("apiKey")))
    {
        appendWarning(warnings, QString("JSON 中的 provider.apiKey 已忽略：密钥只能经 "
                                        "ProviderConfig::setApiKey() 注入（R-3）"));
    }

    QString type;
    if (false == readString(object, QString("type"), base + QString(".type"), &type, error))
    {
        return false;
    }
    if (true == object.contains(QString("type")))
    {
        if (true == type.isEmpty())
        {
            return failField(error, ErrorCode::ConfigInvalidValue, base + QString(".type"),
                             QString("provider.type 不能为空（v1 只支持 openai-compatible）"));
        }
        if (QString(kOpenAiCompatibleType) != type)
        {
            return failField(error, ErrorCode::ConfigUnknownProvider, base + QString(".type"),
                             QString("未知的后端类型：%1（v1 只支持 openai-compatible）").arg(type));
        }
        provider->type = type;
    }

    QString baseUrl;
    if (false == readString(object, QString("baseUrl"), base + QString(".baseUrl"), &baseUrl,
                            error))
    {
        return false;
    }
    if (false == object.contains(QString("baseUrl")))
    {
        // 缺失时保持预设值（deepSeekDefaults() 已填好官方入口）
    }
    else if (false == isValidBaseUrl(baseUrl))
    {
        return failField(error, ErrorCode::ConfigInvalidValue, base + QString(".baseUrl"),
                         QString("baseUrl 非法：必须 https，明文 http 只允许本机地址"));
    }
    else
    {
        provider->baseUrl = baseUrl;
    }

    QString model;
    if (false == readString(object, QString("model"), base + QString(".model"), &model, error))
    {
        return false;
    }
    if (true == object.contains(QString("model")))
    {
        provider->model = model;
    }

    QString apiKeyEnv;
    if (false == readString(object, QString("apiKeyEnv"), base + QString(".apiKeyEnv"), &apiKeyEnv,
                            error))
    {
        return false;
    }
    if (true == object.contains(QString("apiKeyEnv")))
    {
        provider->apiKeyEnv = apiKeyEnv;
    }

    // 数值字段：范围与 03 §6.2 的字段表逐一对应
    if (false == readInt(object, QString("cancelFallbackMs"), base + QString(".cancelFallbackMs"),
                         1000, 300000, &provider->cancelFallbackMs, error))
    {
        return false;
    }
    if (false == readInt(object, QString("requestTimeoutMs"), base + QString(".requestTimeoutMs"),
                         0, 600000, &provider->requestTimeoutMs, error))
    {
        return false;
    }
    if (false == readInt(object, QString("connectTimeoutMs"), base + QString(".connectTimeoutMs"),
                         1000, 120000, &provider->connectTimeoutMs, error))
    {
        return false;
    }
    if (false == readInt(object, QString("streamIdleTimeoutMs"),
                         base + QString(".streamIdleTimeoutMs"), 1000, 600000,
                         &provider->streamIdleTimeoutMs, error))
    {
        return false;
    }
    if (false == readInt(object, QString("maxRetries"), base + QString(".maxRetries"), 0, 5,
                         &provider->maxRetries, error))
    {
        return false;
    }
    if (false == readInt(object, QString("retryBackoffMs"), base + QString(".retryBackoffMs"),
                         100, 10000, &provider->retryBackoffMs, error))
    {
        return false;
    }
    if (false == readInt(object, QString("maxRetryBackoffMs"),
                         base + QString(".maxRetryBackoffMs"), 100, 600000,
                         &provider->maxRetryBackoffMs, error))
    {
        return false;
    }

    // 附加请求头：字符串键值对
    if (true == object.contains(QString("extraHeaders")))
    {
        QJsonObject headers;
        if (false == readObject(object, QString("extraHeaders"), base + QString(".extraHeaders"),
                                &headers, error))
        {
            return false;
        }
        QHash<QString, QString> parsedHeaders;
        const QStringList headerKeys = headers.keys();
        for (int index = 0; index < headerKeys.size(); ++index)
        {
            const QJsonValue headerValue = headers.value(headerKeys.at(index));
            if (false == headerValue.isString())
            {
                return failField(error, ErrorCode::ConfigInvalidType,
                                 base + QString(".extraHeaders"),
                                 QString("provider.extraHeaders 的值必须是字符串"));
            }
            parsedHeaders.insert(headerKeys.at(index), headerValue.toString());
        }
        provider->extraHeaders = parsedHeaders;
    }

    // 厂商扩展字段：预设打底 + 用户顶层键浅覆盖（R-9 与 02 §3.2 一致）
    if (true == object.contains(QString("extraBody")))
    {
        QJsonObject extraBody;
        if (false == readObject(object, QString("extraBody"), base + QString(".extraBody"),
                                &extraBody, error))
        {
            return false;
        }
        QJsonObject merged = provider->extraBody;
        const QStringList extraKeys = extraBody.keys();
        for (int index = 0; index < extraKeys.size(); ++index)
        {
            merged.insert(extraKeys.at(index), extraBody.value(extraKeys.at(index)));
        }
        provider->extraBody = merged;
    }

    return true;
}

/**
 * @brief 解析 `context` 段（压缩阈值、保留条数、策略名）。
 * @param[in]  object     context 对象
 * @param[out] context    目标配置
 * @param[out] error      错误出参
 * @param[out] warnings   告警出参
 * @return true 成功；false 字段错误
 */
bool parseContext(const QJsonObject &object, ContextConfig *context,
                  Error *error, QStringList *warnings)
{
    const QString base(QString("context"));
    checkUnknownKeys(object,
                     QStringList() << QString("compressThresholdTokens")
                                   << QString("keepRecentMessages") << QString("compressStrategy"),
                     base, warnings);

    if (false == readInt(object, QString("compressThresholdTokens"),
                         base + QString(".compressThresholdTokens"), 1024, 1000000,
                         &context->compressThresholdTokens, error))
    {
        return false;
    }
    if (false == readInt(object, QString("keepRecentMessages"),
                         base + QString(".keepRecentMessages"), 1, 64,
                         &context->keepRecentMessages, error))
    {
        return false;
    }

    QString strategy;
    if (false == readString(object, QString("compressStrategy"), base + QString(".compressStrategy"),
                            &strategy, error))
    {
        return false;
    }
    if (true == object.contains(QString("compressStrategy")))
    {
        if (QString("drop-oldest") != strategy)
        {
            return failField(error, ErrorCode::ConfigInvalidValue,
                             base + QString(".compressStrategy"),
                             QString("不支持的压缩策略：%1（一期只支持 drop-oldest）").arg(strategy));
        }
        context->compressStrategy = strategy;
    }
    return true;
}

/**
 * @brief 解析 `tools` 段（围栏、并发上限、过滤器与四个内置工具配置）。
 * @param[in]  object     tools 对象
 * @param[out] tools      目标配置
 * @param[out] error      错误出参
 * @param[out] warnings   告警出参
 * @return true 成功；false 字段错误
 */
bool parseTools(const QJsonObject &object, ToolsConfig *tools,
                Error *error, QStringList *warnings)
{
    const QString base(QString("tools"));
    checkUnknownKeys(object,
                     QStringList() << QString("workspaceRoot") << QString("maxParallelCalls")
                                   << QString("disabled") << QString("osInfo")
                                   << QString("fileRead") << QString("fileWrite")
                                   << QString("shell"),
                     base, warnings);

    QString workspaceRoot;
    if (false == readString(object, QString("workspaceRoot"), base + QString(".workspaceRoot"),
                            &workspaceRoot, error))
    {
        return false;
    }
    if (true == object.contains(QString("workspaceRoot")))
    {
        tools->workspaceRoot = workspaceRoot;
    }

    if (false == readInt(object, QString("maxParallelCalls"), base + QString(".maxParallelCalls"),
                         1, 8, &tools->maxParallelCalls, error))
    {
        return false;
    }

    QStringList disabled;
    if (false == readStringList(object, QString("disabled"), base + QString(".disabled"), &disabled,
                                error))
    {
        return false;
    }
    if (true == object.contains(QString("disabled")))
    {
        tools->disabled = disabled;
        for (int index = 0; index < disabled.size(); ++index)
        {
            if (false == isBuiltinToolName(disabled.at(index)))
            {
                appendWarning(warnings, QString("tools.disabled 中的工具 %1 尚未注册（稍后注册亦可）")
                                            .arg(disabled.at(index)));
            }
        }
    }

    // ---------------- os_info ----------------
    if (true == object.contains(QString("osInfo")))
    {
        QJsonObject osInfo;
        const QString osBase = base + QString(".osInfo");
        if (false == readObject(object, QString("osInfo"), osBase, &osInfo, error))
        {
            return false;
        }
        checkUnknownKeys(osInfo, QStringList() << QString("enabled") << QString("includeHostName"),
                         osBase, warnings);
        if (false == readBool(osInfo, QString("enabled"), osBase + QString(".enabled"),
                              &tools->osInfo.enabled, error))
        {
            return false;
        }
        if (false == readBool(osInfo, QString("includeHostName"),
                              osBase + QString(".includeHostName"), &tools->osInfo.includeHostName,
                              error))
        {
            return false;
        }
    }

    // ---------------- file_read ----------------
    if (true == object.contains(QString("fileRead")))
    {
        QJsonObject fileRead;
        const QString readBase = base + QString(".fileRead");
        if (false == readObject(object, QString("fileRead"), readBase, &fileRead, error))
        {
            return false;
        }
        checkUnknownKeys(fileRead, QStringList() << QString("enabled") << QString("maxBytes"),
                         readBase, warnings);
        if (false == readBool(fileRead, QString("enabled"), readBase + QString(".enabled"),
                              &tools->fileRead.enabled, error))
        {
            return false;
        }
        if (false == readInt(fileRead, QString("maxBytes"), readBase + QString(".maxBytes"),
                             1024, 4194304, &tools->fileRead.maxBytes, error))
        {
            return false;
        }
    }

    // ---------------- file_write ----------------
    if (true == object.contains(QString("fileWrite")))
    {
        QJsonObject fileWrite;
        const QString writeBase = base + QString(".fileWrite");
        if (false == readObject(object, QString("fileWrite"), writeBase, &fileWrite, error))
        {
            return false;
        }
        checkUnknownKeys(fileWrite,
                         QStringList() << QString("enabled") << QString("maxBytes")
                                       << QString("allowOverwrite") << QString("createParentDirs"),
                         writeBase, warnings);
        if (false == readBool(fileWrite, QString("enabled"), writeBase + QString(".enabled"),
                              &tools->fileWrite.enabled, error))
        {
            return false;
        }
        if (false == readInt(fileWrite, QString("maxBytes"), writeBase + QString(".maxBytes"),
                             1024, 8388608, &tools->fileWrite.maxBytes, error))
        {
            return false;
        }
        if (false == readBool(fileWrite, QString("allowOverwrite"),
                              writeBase + QString(".allowOverwrite"),
                              &tools->fileWrite.allowOverwrite, error))
        {
            return false;
        }
        if (false == readBool(fileWrite, QString("createParentDirs"),
                              writeBase + QString(".createParentDirs"),
                              &tools->fileWrite.createParentDirs, error))
        {
            return false;
        }
    }

    // ---------------- shell ----------------
    if (true == object.contains(QString("shell")))
    {
        QJsonObject shell;
        const QString shellBase = base + QString(".shell");
        if (false == readObject(object, QString("shell"), shellBase, &shell, error))
        {
            return false;
        }
        checkUnknownKeys(shell,
                         QStringList() << QString("enabled") << QString("timeoutMs")
                                       << QString("maxOutputBytes") << QString("inheritEnv")
                                       << QString("envPassthrough") << QString("allowCwdOverride"),
                         shellBase, warnings);
        if (false == readBool(shell, QString("enabled"), shellBase + QString(".enabled"),
                              &tools->shell.enabled, error))
        {
            return false;
        }
        if (false == readInt(shell, QString("timeoutMs"), shellBase + QString(".timeoutMs"),
                             1000, 600000, &tools->shell.timeoutMs, error))
        {
            return false;
        }
        if (false == readInt(shell, QString("maxOutputBytes"),
                             shellBase + QString(".maxOutputBytes"), 1024, 1048576,
                             &tools->shell.maxOutputBytes, error))
        {
            return false;
        }
        if (false == readBool(shell, QString("inheritEnv"), shellBase + QString(".inheritEnv"),
                              &tools->shell.inheritEnv, error))
        {
            return false;
        }
        if (false == readStringList(shell, QString("envPassthrough"),
                                    shellBase + QString(".envPassthrough"),
                                    &tools->shell.envPassthrough, error))
        {
            return false;
        }
        if (false == readBool(shell, QString("allowCwdOverride"),
                              shellBase + QString(".allowCwdOverride"),
                              &tools->shell.allowCwdOverride, error))
        {
            return false;
        }
    }

    return true;
}

/**
 * @brief 解析 `policy` 段（危险命令档位、确认开关、轮数上限、白名单）。
 * @param[in]  object     policy 对象
 * @param[out] policy     目标策略
 * @param[out] error      错误出参
 * @param[out] warnings   告警出参
 * @return true 成功；false 字段错误
 */
bool parsePolicy(const QJsonObject &object, ToolPolicy *policy,
                 Error *error, QStringList *warnings)
{
    const QString base(QString("policy"));
    checkUnknownKeys(object,
                     QStringList() << QString("dangerousCommandPolicy")
                                   << QString("requireConfirmationForWrite")
                                   << QString("requireConfirmationForShell")
                                   << QString("confirmationTimeoutMs") << QString("maxToolRounds")
                                   << QString("allowedTools"),
                     base, warnings);

    QString policyName;
    if (false == readString(object, QString("dangerousCommandPolicy"),
                            base + QString(".dangerousCommandPolicy"), &policyName, error))
    {
        return false;
    }
    if (true == object.contains(QString("dangerousCommandPolicy")))
    {
        if (QString("deny") == policyName)
        {
            policy->dangerousCommandPolicy = DangerousCommandPolicy::Deny;
        }
        else if (QString("ask") == policyName)
        {
            policy->dangerousCommandPolicy = DangerousCommandPolicy::AskHost;
        }
        else if (QString("allow") == policyName)
        {
            policy->dangerousCommandPolicy = DangerousCommandPolicy::Allow;
        }
        else
        {
            return failField(error, ErrorCode::ConfigInvalidValue,
                             base + QString(".dangerousCommandPolicy"),
                             QString("未知的危险命令档位：%1（只接受 deny/ask/allow）").arg(policyName));
        }
    }

    if (false == readBool(object, QString("requireConfirmationForWrite"),
                          base + QString(".requireConfirmationForWrite"),
                          &policy->requireConfirmationForWrite, error))
    {
        return false;
    }
    if (false == readBool(object, QString("requireConfirmationForShell"),
                          base + QString(".requireConfirmationForShell"),
                          &policy->requireConfirmationForShell, error))
    {
        return false;
    }
    if (false == readInt(object, QString("confirmationTimeoutMs"),
                         base + QString(".confirmationTimeoutMs"), 1000, 300000,
                         &policy->confirmationTimeoutMs, error))
    {
        return false;
    }
    if (false == readInt(object, QString("maxToolRounds"), base + QString(".maxToolRounds"),
                         1, 20, &policy->maxToolRounds, error))
    {
        return false;
    }

    QStringList allowedTools;
    if (false == readStringList(object, QString("allowedTools"), base + QString(".allowedTools"),
                                &allowedTools, error))
    {
        return false;
    }
    if (true == object.contains(QString("allowedTools")))
    {
        policy->allowedTools = allowedTools;
        for (int index = 0; index < allowedTools.size(); ++index)
        {
            if (false == isBuiltinToolName(allowedTools.at(index)))
            {
                appendWarning(warnings,
                              QString("policy.allowedTools 中的工具 %1 尚未注册（稍后注册亦可）")
                                  .arg(allowedTools.at(index)));
            }
        }
    }

    return true;
}

/**
 * @brief 解析 `logging` 段（级别与脱敏开关）。
 * @param[in]  object     logging 对象
 * @param[out] logging    目标配置
 * @param[out] error      错误出参
 * @param[out] warnings   告警出参
 * @return true 成功；false 字段错误
 */
bool parseLogging(const QJsonObject &object, LoggingConfig *logging,
                  Error *error, QStringList *warnings)
{
    const QString base(QString("logging"));
    checkUnknownKeys(object,
                     QStringList() << QString("level") << QString("logToolArguments")
                                   << QString("logAbsolutePaths"),
                     base, warnings);

    QString level;
    if (false == readString(object, QString("level"), base + QString(".level"), &level, error))
    {
        return false;
    }
    if (true == object.contains(QString("level")))
    {
        if (QString("debug") == level)
        {
            logging->level = LogLevel::Debug;
        }
        else if (QString("info") == level)
        {
            logging->level = LogLevel::Info;
        }
        else if (QString("warning") == level)
        {
            logging->level = LogLevel::Warning;
        }
        else if (QString("critical") == level)
        {
            logging->level = LogLevel::Critical;
        }
        else if (QString("off") == level)
        {
            logging->level = LogLevel::Off;
        }
        else
        {
            return failField(error, ErrorCode::ConfigInvalidValue, base + QString(".level"),
                             QString("未知的日志级别：%1（只接受 debug/info/warning/critical/off）")
                                 .arg(level));
        }
    }

    if (false == readBool(object, QString("logToolArguments"),
                          base + QString(".logToolArguments"), &logging->logToolArguments, error))
    {
        return false;
    }
    if (false == readBool(object, QString("logAbsolutePaths"),
                          base + QString(".logAbsolutePaths"), &logging->logAbsolutePaths, error))
    {
        return false;
    }
    return true;
}

} // namespace

Config Config::deepSeekDefaults()
{
    // 默认值的唯一出处：厂商改名只改这里（02 分册 §4.1、03 分册 §6.2）
    Config config;

    // DeepSeek 预设：关闭思考模式，保证"默认行为 = OpenAI 行为"
    QJsonObject thinking;
    thinking.insert(QString("type"), QString("disabled"));
    QJsonObject extraBody;
    extraBody.insert(QString("thinking"), thinking);
    config.provider.extraBody = extraBody;

    return config;
}

bool Config::fromJson(const QJsonObject &json, Config *out, Error *error, QStringList *warnings)
{
    clearError(error);
    if (nullptr != warnings)
    {
        warnings->clear();
    }
    if (nullptr == out)
    {
        return failField(error, ErrorCode::InvalidArgument, QString("Config"),
                         QString("配置解析出参 out 为空"));
    }

    // 基底必须是预设而非裸 Config{}（tst_config 的 fromJson_emptyObject 用例）
    Config parsed = deepSeekDefaults();

    // ---------------- configVersion ----------------
    if (true == json.contains(QString("configVersion")))
    {
        const QJsonValue versionValue = json.value(QString("configVersion"));
        if (false == versionValue.isDouble())
        {
            return failField(error, ErrorCode::ConfigInvalidType, QString("configVersion"),
                             QString("configVersion 必须是整数"));
        }
        const int version = versionValue.toInt();
        if (version > kSupportedConfigVersion)
        {
            return failField(error, ErrorCode::ConfigUnsupportedVersion,
                             QString("configVersion"),
                             QString("配置版本 %1 高于库支持的版本 %2，请升级库")
                                 .arg(version).arg(kSupportedConfigVersion));
        }
        if (version < kSupportedConfigVersion)
        {
            appendWarning(warnings, QString::fromUtf8(kLowerVersionWarning));
        }
    }

    // 顶层未知字段：告警但不失败（向前兼容）
    checkUnknownKeys(json,
                     QStringList() << QString("configVersion") << QString("provider")
                                   << QString("context") << QString("tools") << QString("policy")
                                   << QString("logging"),
                     QString(), warnings);

    // ---------------- 各段 ----------------
    QJsonObject provider;
    if (false == readObject(json, QString("provider"), QString("provider"), &provider, error))
    {
        return false;
    }
    if (false == parseProvider(provider, &parsed.provider, error, warnings))
    {
        return false;
    }

    QJsonObject context;
    if (false == readObject(json, QString("context"), QString("context"), &context, error))
    {
        return false;
    }
    if (false == parseContext(context, &parsed.context, error, warnings))
    {
        return false;
    }

    QJsonObject tools;
    if (false == readObject(json, QString("tools"), QString("tools"), &tools, error))
    {
        return false;
    }
    if (false == parseTools(tools, &parsed.tools, error, warnings))
    {
        return false;
    }

    QJsonObject policy;
    if (false == readObject(json, QString("policy"), QString("policy"), &policy, error))
    {
        return false;
    }
    if (false == parsePolicy(policy, &parsed.policy, error, warnings))
    {
        return false;
    }

    QJsonObject logging;
    if (false == readObject(json, QString("logging"), QString("logging"), &logging, error))
    {
        return false;
    }
    if (false == parseLogging(logging, &parsed.logging, error, warnings))
    {
        return false;
    }

    // 解析完成后统一做跨字段校验（空串、下限关系、围栏绝对路径等）
    if (false == parsed.validate(error, nullptr))
    {
        return false;
    }

    *out = parsed;
    return true;
}

bool Config::validate(Error *error, QStringList *warnings) const
{
    clearError(error);

    // ---------------- provider ----------------
    if (true == provider.type.isEmpty())
    {
        return failField(error, ErrorCode::ConfigInvalidValue, QString("provider.type"),
                         QString("provider.type 不能为空（v1 只支持 openai-compatible）"));
    }
    if (QString(kOpenAiCompatibleType) != provider.type)
    {
        return failField(error, ErrorCode::ConfigUnknownProvider, QString("provider.type"),
                         QString("未知的后端类型：%1（v1 只支持 openai-compatible）")
                             .arg(provider.type));
    }
    if (false == isValidBaseUrl(provider.baseUrl))
    {
        return failField(error, ErrorCode::ConfigInvalidValue, QString("provider.baseUrl"),
                         QString("baseUrl 非法：必须 https，明文 http 只允许本机地址"));
    }
    if (true == provider.model.isEmpty())
    {
        return failField(error, ErrorCode::ConfigMissingKey, QString("provider.model"),
                         QString("provider.model 必填（模型名不能为空）"));
    }
    if ((provider.cancelFallbackMs < 1000) || (provider.cancelFallbackMs > 300000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("provider.cancelFallbackMs"),
                         QString("provider.cancelFallbackMs 超出允许范围 1000～300000"));
    }
    if ((provider.requestTimeoutMs < 0) || (provider.requestTimeoutMs > 600000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("provider.requestTimeoutMs"),
                         QString("provider.requestTimeoutMs 超出允许范围 0～600000"));
    }
    if ((provider.connectTimeoutMs < 1000) || (provider.connectTimeoutMs > 120000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("provider.connectTimeoutMs"),
                         QString("provider.connectTimeoutMs 超出允许范围 1000～120000"));
    }
    if ((provider.streamIdleTimeoutMs < 1000) || (provider.streamIdleTimeoutMs > 600000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("provider.streamIdleTimeoutMs"),
                         QString("provider.streamIdleTimeoutMs 超出允许范围 1000～600000"));
    }
    if ((provider.maxRetries < 0) || (provider.maxRetries > 5))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, QString("provider.maxRetries"),
                         QString("provider.maxRetries 超出允许范围 0～5"));
    }
    if ((provider.retryBackoffMs < 100) || (provider.retryBackoffMs > 10000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, QString("provider.retryBackoffMs"),
                         QString("provider.retryBackoffMs 超出允许范围 100～10000"));
    }
    if (provider.maxRetryBackoffMs < provider.retryBackoffMs)
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("provider.maxRetryBackoffMs"),
                         QString("provider.maxRetryBackoffMs 不得小于 retryBackoffMs"));
    }

    // ---------------- context ----------------
    if ((context.compressThresholdTokens < 1024) || (context.compressThresholdTokens > 1000000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("context.compressThresholdTokens"),
                         QString("context.compressThresholdTokens 超出允许范围 1024～1000000"));
    }
    if ((context.keepRecentMessages < 1) || (context.keepRecentMessages > 64))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("context.keepRecentMessages"),
                         QString("context.keepRecentMessages 超出允许范围 1～64"));
    }
    if ((QString("drop-oldest") != context.compressStrategy))
    {
        return failField(error, ErrorCode::ConfigInvalidValue,
                         QString("context.compressStrategy"),
                         QString("不支持的压缩策略：%1（一期只支持 drop-oldest）")
                             .arg(context.compressStrategy));
    }

    // ---------------- tools ----------------
    if (false == tools.workspaceRoot.isEmpty())
    {
        if (false == isAbsolutePath(tools.workspaceRoot))
        {
            return failField(error, ErrorCode::ConfigInvalidWorkspaceRoot,
                             QString("tools.workspaceRoot"),
                             QString("围栏根必须是绝对路径（不得依赖当前工作目录）"));
        }
    }
    if ((tools.maxParallelCalls < 1) || (tools.maxParallelCalls > 8))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, QString("tools.maxParallelCalls"),
                         QString("tools.maxParallelCalls 超出允许范围 1～8"));
    }
    if ((tools.fileRead.maxBytes < 1024) || (tools.fileRead.maxBytes > 4194304))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, QString("tools.fileRead.maxBytes"),
                         QString("tools.fileRead.maxBytes 超出允许范围 1024～4194304"));
    }
    if ((tools.fileWrite.maxBytes < 1024) || (tools.fileWrite.maxBytes > 8388608))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, QString("tools.fileWrite.maxBytes"),
                         QString("tools.fileWrite.maxBytes 超出允许范围 1024～8388608"));
    }
    if ((tools.shell.timeoutMs < 1000) || (tools.shell.timeoutMs > 600000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, QString("tools.shell.timeoutMs"),
                         QString("tools.shell.timeoutMs 超出允许范围 1000～600000"));
    }
    if ((tools.shell.maxOutputBytes < 1024) || (tools.shell.maxOutputBytes > 1048576))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("tools.shell.maxOutputBytes"),
                         QString("tools.shell.maxOutputBytes 超出允许范围 1024～1048576"));
    }
    // 围栏为空时文件/Shell 不可用（fail-closed）：启用但无围栏只告警，执行期仍拒绝
    if (true == tools.workspaceRoot.isEmpty())
    {
        const bool fileToolEnabled = (true == tools.fileRead.enabled) || (true == tools.fileWrite.enabled)
            || (true == tools.shell.enabled);
        if (true == fileToolEnabled)
        {
            appendWarning(warnings,
                          QString("tools.workspaceRoot 为空：文件与 Shell 工具将 fail-closed 不可用"));
        }
    }

    // ---------------- policy ----------------
    if ((policy.confirmationTimeoutMs < 1000) || (policy.confirmationTimeoutMs > 300000))
    {
        return failField(error, ErrorCode::ConfigInvalidRange,
                         QString("policy.confirmationTimeoutMs"),
                         QString("policy.confirmationTimeoutMs 超出允许范围 1000～300000"));
    }
    if ((policy.maxToolRounds < 1) || (policy.maxToolRounds > 20))
    {
        return failField(error, ErrorCode::ConfigInvalidRange, QString("policy.maxToolRounds"),
                         QString("policy.maxToolRounds 超出允许范围 1～20"));
    }

    return true;
}

QJsonObject Config::toJson() const
{
    QJsonObject json;
    json.insert(QString("configVersion"), kSupportedConfigVersion);

    // provider：密钥由 ProviderConfig::toJson() 打码（R-3）
    json.insert(QString("provider"), provider.toJson());

    QJsonObject contextJson;
    contextJson.insert(QString("compressThresholdTokens"), context.compressThresholdTokens);
    contextJson.insert(QString("keepRecentMessages"), context.keepRecentMessages);
    contextJson.insert(QString("compressStrategy"), context.compressStrategy);
    json.insert(QString("context"), contextJson);

    QJsonObject osInfoJson;
    osInfoJson.insert(QString("enabled"), tools.osInfo.enabled);
    osInfoJson.insert(QString("includeHostName"), tools.osInfo.includeHostName);

    QJsonObject fileReadJson;
    fileReadJson.insert(QString("enabled"), tools.fileRead.enabled);
    fileReadJson.insert(QString("maxBytes"), tools.fileRead.maxBytes);

    QJsonObject fileWriteJson;
    fileWriteJson.insert(QString("enabled"), tools.fileWrite.enabled);
    fileWriteJson.insert(QString("maxBytes"), tools.fileWrite.maxBytes);
    fileWriteJson.insert(QString("allowOverwrite"), tools.fileWrite.allowOverwrite);
    fileWriteJson.insert(QString("createParentDirs"), tools.fileWrite.createParentDirs);

    QJsonObject shellJson;
    shellJson.insert(QString("enabled"), tools.shell.enabled);
    shellJson.insert(QString("timeoutMs"), tools.shell.timeoutMs);
    shellJson.insert(QString("maxOutputBytes"), tools.shell.maxOutputBytes);
    shellJson.insert(QString("inheritEnv"), tools.shell.inheritEnv);
    QJsonArray passthrough;
    for (int index = 0; index < tools.shell.envPassthrough.size(); ++index)
    {
        passthrough.append(tools.shell.envPassthrough.at(index));
    }
    shellJson.insert(QString("envPassthrough"), passthrough);
    shellJson.insert(QString("allowCwdOverride"), tools.shell.allowCwdOverride);

    QJsonArray disabled;
    for (int index = 0; index < tools.disabled.size(); ++index)
    {
        disabled.append(tools.disabled.at(index));
    }

    QJsonObject toolsJson;
    toolsJson.insert(QString("workspaceRoot"), tools.workspaceRoot);
    toolsJson.insert(QString("maxParallelCalls"), tools.maxParallelCalls);
    toolsJson.insert(QString("disabled"), disabled);
    toolsJson.insert(QString("osInfo"), osInfoJson);
    toolsJson.insert(QString("fileRead"), fileReadJson);
    toolsJson.insert(QString("fileWrite"), fileWriteJson);
    toolsJson.insert(QString("shell"), shellJson);
    json.insert(QString("tools"), toolsJson);

    QString policyName(QString("deny"));
    if (DangerousCommandPolicy::AskHost == policy.dangerousCommandPolicy)
    {
        policyName = QString("ask");
    }
    else if (DangerousCommandPolicy::Allow == policy.dangerousCommandPolicy)
    {
        policyName = QString("allow");
    }
    QJsonArray allowedTools;
    for (int index = 0; index < policy.allowedTools.size(); ++index)
    {
        allowedTools.append(policy.allowedTools.at(index));
    }
    QJsonObject policyJson;
    policyJson.insert(QString("dangerousCommandPolicy"), policyName);
    policyJson.insert(QString("requireConfirmationForWrite"), policy.requireConfirmationForWrite);
    policyJson.insert(QString("requireConfirmationForShell"), policy.requireConfirmationForShell);
    policyJson.insert(QString("confirmationTimeoutMs"), policy.confirmationTimeoutMs);
    policyJson.insert(QString("maxToolRounds"), policy.maxToolRounds);
    policyJson.insert(QString("allowedTools"), allowedTools);
    json.insert(QString("policy"), policyJson);

    QString levelName(QString("info"));
    if (LogLevel::Debug == logging.level)
    {
        levelName = QString("debug");
    }
    else if (LogLevel::Warning == logging.level)
    {
        levelName = QString("warning");
    }
    else if (LogLevel::Critical == logging.level)
    {
        levelName = QString("critical");
    }
    else if (LogLevel::Off == logging.level)
    {
        levelName = QString("off");
    }
    QJsonObject loggingJson;
    loggingJson.insert(QString("level"), levelName);
    loggingJson.insert(QString("logToolArguments"), logging.logToolArguments);
    loggingJson.insert(QString("logAbsolutePaths"), logging.logAbsolutePaths);
    json.insert(QString("logging"), loggingJson);

    return json;
}

} // namespace axon
