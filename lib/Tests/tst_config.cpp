/**
 * @file   tst_config.cpp
 * @brief  配置值对象单元测试（单元层：无网络、无文件、无进程、毫秒级）。
 *
 * 覆盖范围（对应主文档 §10.2 与 03 分册 §6）：
 * - `Config::deepSeekDefaults()` 的默认值表（03 §6.2 逐项断言）；
 * - `fromJson` 的字段缺失 / 未知字段告警 / 类型 / 范围 / 枚举 / 版本 / 密钥不读取；
 * - `validate` 的范围、`baseUrl` 规则、围栏绝对路径校验、空密钥允许；
 * - `toJson` 的 apiKey 打码、configVersion 与往返一致性。
 *
 * 约束：不联网、不读文件、不 sleep（无异步等待；失败即 QVERIFY/QCOMPARE）。
 * 未编译验证：仓库当前无 C++ 编译器与 Qt 套件，本文件尚未编译运行。
 *
 * 沿用口径：设计文档中的「默认值」以 `Config::deepSeekDefaults()` 为准；
 * 裸 `Config{}` 不是 DeepSeek 预设（`provider.extraBody` 为空，见 m-13）。
 */
#include <QtTest/QtTest>

#include <QtCore/QByteArray>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonValue>
#include <QtCore/QString>
#include <QtCore/QStringList>

#include <Axon/Config.h>

namespace {

/// 构造只含一个键的 JSON 对象（测试用，避免到处写 initializer_list）
QJsonObject objectWith(const QString &key, const QJsonValue &value)
{
    QJsonObject object;
    object.insert(key, value);
    return object;
}

/// 构造 {"provider": {...}} 的配置根对象（测试用）
QJsonObject rootWithProvider(const QJsonObject &provider)
{
    return objectWith(QString("provider"), provider);
}

} // namespace

/**
 * @brief 配置值对象测试类（QtTest）。
 *
 * 线程/环境：单线程、无事件循环依赖；所有断言都是同步的（不涉及 Client/Request）。
 */
class TestConfig : public QObject
{
    Q_OBJECT

private slots:
    /// deepSeekDefaults() 覆盖 03 §6.2 的默认值表
    void deepSeekDefaults_matchesDocumentedTable();

    /// 裸 Config{} 只有字段默认值，不是 DeepSeek 预设（provider.extraBody 为空）
    void bareConfig_isNotDeepSeekPreset();

    /// fromJson({}) 等价于 deepSeekDefaults()（字段缺失用默认值）
    void fromJson_emptyObject_equalsDeepSeekDefaults();

    /// 未知字段只进 warnings，不影响加载（向前兼容）
    void fromJson_unknownFields_areWarningsNotErrors();

    /// 未注册的工具名只警告，不失败（03 §6.4）
    void fromJson_unknownToolNames_areWarningsNotErrors();

    /// 字段类型错误 → ConfigInvalidType + fieldPath
    void fromJson_typeError_returnsConfigInvalidType();

    /// 数值越界 → ConfigInvalidRange + fieldPath
    void fromJson_rangeError_returnsConfigInvalidRange();

    /// 枚举取值非法 → ConfigInvalidValue + fieldPath
    void fromJson_unknownEnumValue_returnsConfigInvalidValue();

    /// 未知后端类型 → ConfigUnknownProvider
    void fromJson_unknownProvider_returnsConfigUnknownProvider();

    /// baseUrl 规则：非 https、明文 http 指向非本机 → ConfigInvalidValue
    void fromJson_badBaseUrl_returnsConfigInvalidValue();

    /// configVersion 高于库支持 → ConfigUnsupportedVersion
    void fromJson_unsupportedVersion_fails();

    /// configVersion 低于库支持 → 接受并警告（一期无历史版本）
    void fromJson_lowerVersion_isAcceptedWithWarning();

    /// fromJson 不读取密钥（密钥只能经 ProviderConfig::setApiKey 注入）
    void fromJson_doesNotReadApiKey();

    /// JSON 的 extraBody 用户键生效（配置层是整体替换还是与预设合并由 N-03 待裁决，
    /// 本用例只锁"用户键生效"，不锁预设键的存留）
    void fromJson_extraBody_isApplied();

    /// error/warnings 传 nullptr 时行为不变（不崩溃、不填充）
    void fromJson_nullOutParams_areAllowed();

    /// deepSeekDefaults() 通过 validate()
    void validate_deepSeekDefaults_passes();

    /// validate() 不强制要求密钥（R-3：兼容免鉴权的本地网关）
    void validate_doesNotRequireApiKey();

    /// validate() 的数值范围校验带 fieldPath
    void validate_rangeViolations_haveFieldPath();

    /// validate() 要求 workspaceRoot 为绝对路径（空表示未配置，允许）
    void validate_workspaceRoot_mustBeAbsolute();

    /// toJson() 把 apiKey 打码为 ***，且不泄漏原文
    void toJson_masksApiKey();

    /// toJson() 输出 configVersion 与主要默认字段
    void toJson_containsConfigVersion();

    /// deepSeekDefaults() → toJson → fromJson 往返一致
    void toJson_roundTripsThroughFromJson();
};

void TestConfig::deepSeekDefaults_matchesDocumentedTable()
{
    const axon::Config config = axon::Config::deepSeekDefaults();

    // provider（02 §4.1 / 03 §6.2）
    QCOMPARE(config.provider.type, QString("openai-compatible"));
    QCOMPARE(config.provider.baseUrl, QString("https://api.deepseek.com"));
    QCOMPARE(config.provider.model, QString("deepseek-flash"));
    QCOMPARE(config.provider.apiKeyEnv, QString("DEEPSEEK_API_KEY"));
    QCOMPARE(config.provider.cancelFallbackMs, 30000);
    QCOMPARE(config.provider.requestTimeoutMs, 0);
    QCOMPARE(config.provider.connectTimeoutMs, 10000);
    QCOMPARE(config.provider.streamIdleTimeoutMs, 120000);
    QCOMPARE(config.provider.maxRetries, 0);
    QCOMPARE(config.provider.retryBackoffMs, 500);
    QCOMPARE(config.provider.maxRetryBackoffMs, 8000);
    QVERIFY(config.provider.extraHeaders.isEmpty());
    QCOMPARE(config.provider.extraBody.value(QString("thinking")).toObject()
                 .value(QString("type")).toString(),
             QString("disabled"));

    // context
    QCOMPARE(config.context.compressThresholdTokens, 24576);
    QCOMPARE(config.context.keepRecentMessages, 8);
    QCOMPARE(config.context.compressStrategy, QString("drop-oldest"));

    // tools：默认全关 + 围栏空 + 各上限
    QVERIFY(config.tools.workspaceRoot.isEmpty());
    QCOMPARE(config.tools.maxParallelCalls, 1);
    QVERIFY(config.tools.disabled.isEmpty());
    QVERIFY(false == config.tools.osInfo.enabled);
    QVERIFY(false == config.tools.osInfo.includeHostName);
    QVERIFY(false == config.tools.fileRead.enabled);
    QCOMPARE(config.tools.fileRead.maxBytes, 262144);
    QVERIFY(false == config.tools.fileWrite.enabled);
    QCOMPARE(config.tools.fileWrite.maxBytes, 1048576);
    QVERIFY(false == config.tools.fileWrite.allowOverwrite);
    QVERIFY(false == config.tools.fileWrite.createParentDirs);
    QVERIFY(false == config.tools.shell.enabled);
    QCOMPARE(config.tools.shell.timeoutMs, 30000);
    QCOMPARE(config.tools.shell.maxOutputBytes, 65536);
    QVERIFY(false == config.tools.shell.inheritEnv);
    QVERIFY(false == config.tools.shell.allowCwdOverride);
    QCOMPARE(config.tools.shell.envPassthrough,
             QStringList() << QString("PATH") << QString("SystemRoot") << QString("COMSPEC")
                           << QString("PATHEXT") << QString("TEMP") << QString("TMP")
                           << QString("HOME") << QString("USERPROFILE") << QString("LANG")
                           << QString("LC_ALL") << QString("SHELL"));

    // policy（ToolPolicy，默认 fail-closed）
    QVERIFY(axon::DangerousCommandPolicy::Deny == config.policy.dangerousCommandPolicy);
    QVERIFY(false == config.policy.requireConfirmationForWrite);
    QVERIFY(false == config.policy.requireConfirmationForShell);
    QCOMPARE(config.policy.confirmationTimeoutMs, 30000);
    QCOMPARE(config.policy.maxToolRounds, 5);
    QVERIFY(config.policy.allowedTools.isEmpty());

    // logging
    QVERIFY(axon::LogLevel::Info == config.logging.level);
    QVERIFY(false == config.logging.logToolArguments);
    QVERIFY(false == config.logging.logAbsolutePaths);
}

void TestConfig::bareConfig_isNotDeepSeekPreset()
{
    const axon::Config bare;

    // 裸构造：字段默认值（工具全关、阈值默认），但 provider.extraBody 为空 →
    // 不会关闭 DeepSeek 的思考模式，因此不是"DeepSeek 预设"。
    QVERIFY(bare.provider.extraBody.isEmpty());
    QVERIFY(false == bare.provider.extraBody.contains(QString("thinking")));
    QVERIFY(false == bare.tools.osInfo.enabled);
    QVERIFY(false == bare.tools.shell.enabled);
    QVERIFY(axon::LogLevel::Info == bare.logging.level);
}

void TestConfig::fromJson_emptyObject_equalsDeepSeekDefaults()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // 空对象也要能跑起来：全部字段取默认值（03 §6.4）
    QVERIFY(true == axon::Config::fromJson(QJsonObject(), &config, &error, &warnings));
    QVERIFY(false == error.isError());
    QVERIFY(warnings.isEmpty());

    const axon::Config preset = axon::Config::deepSeekDefaults();
    QCOMPARE(config.provider.baseUrl, preset.provider.baseUrl);
    QCOMPARE(config.provider.model, preset.provider.model);
    QCOMPARE(config.provider.connectTimeoutMs, preset.provider.connectTimeoutMs);
    QCOMPARE(config.provider.extraBody, preset.provider.extraBody);
    QCOMPARE(config.context.compressThresholdTokens, preset.context.compressThresholdTokens);
    QCOMPARE(config.tools.shell.timeoutMs, preset.tools.shell.timeoutMs);
    QVERIFY(config.policy.dangerousCommandPolicy == preset.policy.dangerousCommandPolicy);
}

void TestConfig::fromJson_unknownFields_areWarningsNotErrors()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    const QJsonObject root = objectWith(QString("futureTopLevelField"), 42);
    QVERIFY(true == axon::Config::fromJson(root, &config, &error, &warnings));
    QVERIFY(false == error.isError());
    QVERIFY(false == warnings.isEmpty());

    // 嵌套未知字段同样只警告
    QStringList nestedWarnings;
    const QJsonObject provider = objectWith(QString("futureProviderField"), QString("x"));
    QVERIFY(true == axon::Config::fromJson(rootWithProvider(provider), &config, &error,
                                           &nestedWarnings));
    QVERIFY(false == nestedWarnings.isEmpty());

    // 已知字段照常生效
    const QJsonObject modelJson = rootWithProvider(objectWith(QString("model"),
                                                              QString("deepseek-v9")));
    QVERIFY(true == axon::Config::fromJson(modelJson, &config, &error, &nestedWarnings));
    QCOMPARE(config.provider.model, QString("deepseek-v9"));
}

void TestConfig::fromJson_unknownToolNames_areWarningsNotErrors()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // tools.disabled 里的未知工具名：警告，不失败
    const QJsonObject disabledJson =
        objectWith(QString("tools"), objectWith(QString("disabled"),
                                                QJsonArray() << QString("ghost_tool")));
    QVERIFY(true == axon::Config::fromJson(disabledJson, &config, &error, &warnings));
    QVERIFY(false == warnings.isEmpty());

    // policy.allowedTools 里的未注册工具：警告，不失败
    QStringList allowedWarnings;
    const QJsonObject allowedJson =
        objectWith(QString("policy"), objectWith(QString("allowedTools"),
                                                 QJsonArray() << QString("ghost_tool")));
    QVERIFY(true == axon::Config::fromJson(allowedJson, &config, &error, &allowedWarnings));
    QVERIFY(false == allowedWarnings.isEmpty());
}

void TestConfig::fromJson_typeError_returnsConfigInvalidType()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    const QJsonObject provider = objectWith(QString("connectTimeoutMs"), QString("fast"));
    QVERIFY(false == axon::Config::fromJson(rootWithProvider(provider), &config, &error,
                                            &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidType == error.code);
    QCOMPARE(error.fieldPath, QString("provider.connectTimeoutMs"));

    // 布尔字段写成字符串同样按类型错误处理
    axon::Error nestedError;
    const QJsonObject shell = objectWith(QString("inheritEnv"), QString("yes"));
    const QJsonObject tools = objectWith(QString("shell"), shell);
    QVERIFY(false == axon::Config::fromJson(objectWith(QString("tools"), tools), &config,
                                            &nestedError, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidType == nestedError.code);
}

void TestConfig::fromJson_rangeError_returnsConfigInvalidRange()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // connectTimeoutMs 有效范围 1000～120000
    const QJsonObject provider = objectWith(QString("connectTimeoutMs"), 1);
    QVERIFY(false == axon::Config::fromJson(rootWithProvider(provider), &config, &error,
                                            &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidRange == error.code);
    QCOMPARE(error.fieldPath, QString("provider.connectTimeoutMs"));

    // tools.shell.maxOutputBytes 有效范围 1024～1048576
    axon::Error shellError;
    const QJsonObject shell = objectWith(QString("maxOutputBytes"), 200);
    const QJsonObject tools = objectWith(QString("shell"), shell);
    QVERIFY(false == axon::Config::fromJson(objectWith(QString("tools"), tools), &config,
                                            &shellError, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidRange == shellError.code);
    QCOMPARE(shellError.fieldPath, QString("tools.shell.maxOutputBytes"));
}

void TestConfig::fromJson_unknownEnumValue_returnsConfigInvalidValue()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // logging.level 只接受 debug/info/warning/critical/off
    const QJsonObject logging = objectWith(QString("level"), QString("verbose"));
    QVERIFY(false == axon::Config::fromJson(objectWith(QString("logging"), logging), &config,
                                            &error, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidValue == error.code);
    QCOMPARE(error.fieldPath, QString("logging.level"));

    // policy.dangerousCommandPolicy 只接受 deny/ask/allow
    axon::Error policyError;
    const QJsonObject policy = objectWith(QString("dangerousCommandPolicy"), QString("maybe"));
    QVERIFY(false == axon::Config::fromJson(objectWith(QString("policy"), policy), &config,
                                            &policyError, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidValue == policyError.code);
    QCOMPARE(policyError.fieldPath, QString("policy.dangerousCommandPolicy"));
}

void TestConfig::fromJson_unknownProvider_returnsConfigUnknownProvider()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    const QJsonObject provider = objectWith(QString("type"), QString("anthropic"));
    QVERIFY(false == axon::Config::fromJson(rootWithProvider(provider), &config, &error,
                                            &warnings));
    QVERIFY(axon::ErrorCode::ConfigUnknownProvider == error.code);
    QCOMPARE(error.fieldPath, QString("provider.type"));
}

void TestConfig::fromJson_badBaseUrl_returnsConfigInvalidValue()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // 非 https / 非 http：直接拒绝
    const QJsonObject ftpProvider = objectWith(QString("baseUrl"), QString("ftp://example.com"));
    QVERIFY(false == axon::Config::fromJson(rootWithProvider(ftpProvider), &config, &error,
                                            &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidValue == error.code);
    QCOMPARE(error.fieldPath, QString("provider.baseUrl"));

    // 明文 http 只允许本机（防密钥明文外发）
    axon::Error remoteError;
    const QJsonObject remoteProvider =
        objectWith(QString("baseUrl"), QString("http://example.com"));
    QVERIFY(false == axon::Config::fromJson(rootWithProvider(remoteProvider), &config,
                                            &remoteError, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidValue == remoteError.code);

    // 本机明文 http 合法（本地模型网关）
    axon::Error localError;
    const QJsonObject localProvider =
        objectWith(QString("baseUrl"), QString("http://127.0.0.1:11434"));
    QVERIFY(true == axon::Config::fromJson(rootWithProvider(localProvider), &config,
                                           &localError, &warnings));
    QVERIFY(false == localError.isError());
}

void TestConfig::fromJson_unsupportedVersion_fails()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // 当前支持 configVersion = 1；更高版本不猜语义
    const QJsonObject root = objectWith(QString("configVersion"), 2);
    QVERIFY(false == axon::Config::fromJson(root, &config, &error, &warnings));
    QVERIFY(axon::ErrorCode::ConfigUnsupportedVersion == error.code);
    // 03 §6.4 未承诺 fieldPath 的具体取值；若实现填充，只允许指向 configVersion
    QVERIFY((error.fieldPath.isEmpty() || (QString("configVersion") == error.fieldPath)));
}

void TestConfig::fromJson_lowerVersion_isAcceptedWithWarning()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // 一期无历史版本：低版本接受并警告（03 §6.4）
    const QJsonObject root = objectWith(QString("configVersion"), 0);
    QVERIFY(true == axon::Config::fromJson(root, &config, &error, &warnings));
    QVERIFY(false == error.isError());
    QVERIFY(false == warnings.isEmpty());
}

void TestConfig::fromJson_doesNotReadApiKey()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // JSON 里的密钥字段不被读取（密钥只能经 setApiKey 注入，03 §6.5）
    const QJsonObject provider = objectWith(QString("apiKey"), QString("sk-should-be-ignored"));
    QVERIFY(true == axon::Config::fromJson(rootWithProvider(provider), &config, &error,
                                           &warnings));
    QVERIFY(config.provider.apiKey().isEmpty());
}

void TestConfig::fromJson_extraBody_isApplied()
{
    axon::Config config;
    axon::Error error;
    QStringList warnings;

    // 配置层的 extraBody 至少要让用户键生效；"整体替换 vs 与预设合并"属 N-03 待裁决，
    // 因此只断言用户键，不断言预设键（thinking）是否保留。
    // 请求级 RequestOptions::extraBody 才是"顶层键浅覆盖"（R-9）。
    const QJsonObject extraBody = objectWith(QString("customField"), 7);
    const QJsonObject provider = objectWith(QString("extraBody"), extraBody);
    QVERIFY(true == axon::Config::fromJson(rootWithProvider(provider), &config, &error,
                                           &warnings));
    QCOMPARE(config.provider.extraBody.value(QString("customField")).toInt(), 7);
}

void TestConfig::fromJson_nullOutParams_areAllowed()
{
    axon::Config config;
    QStringList warnings;

    // error 为 nullptr 时仍能判定成功/失败，不崩
    QVERIFY(true == axon::Config::fromJson(QJsonObject(), &config, nullptr, &warnings));

    const QJsonObject badProvider = objectWith(QString("connectTimeoutMs"), 1);
    QVERIFY(false == axon::Config::fromJson(rootWithProvider(badProvider), &config,
                                            nullptr, nullptr));
}

void TestConfig::validate_deepSeekDefaults_passes()
{
    axon::Config config = axon::Config::deepSeekDefaults();
    axon::Error error;
    QStringList warnings;

    QVERIFY(true == config.validate(&error, &warnings));
    QVERIFY(false == error.isError());
    QVERIFY(warnings.isEmpty());
}

void TestConfig::validate_doesNotRequireApiKey()
{
    axon::Config config = axon::Config::deepSeekDefaults();
    axon::Error error;
    QStringList warnings;

    // 空密钥合法（本地免鉴权网关）；空密钥在首次请求前才失败（R-3）
    QVERIFY(config.provider.apiKey().isEmpty());
    QVERIFY(true == config.validate(&error, &warnings));
    QVERIFY(false == error.isError());
}

void TestConfig::validate_rangeViolations_haveFieldPath()
{
    axon::Error error;
    QStringList warnings;

    // context.keepRecentMessages 有效范围 1～64
    axon::Config contextConfig = axon::Config::deepSeekDefaults();
    contextConfig.context.keepRecentMessages = 0;
    QVERIFY(false == contextConfig.validate(&error, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidRange == error.code);
    QCOMPARE(error.fieldPath, QString("context.keepRecentMessages"));

    // tools.maxParallelCalls 有效范围 1～8
    axon::Config toolsConfig = axon::Config::deepSeekDefaults();
    toolsConfig.tools.maxParallelCalls = 9;
    QVERIFY(false == toolsConfig.validate(&error, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidRange == error.code);
    QCOMPARE(error.fieldPath, QString("tools.maxParallelCalls"));

    // policy.maxToolRounds 有效范围 1～20
    axon::Config policyConfig = axon::Config::deepSeekDefaults();
    policyConfig.policy.maxToolRounds = 21;
    QVERIFY(false == policyConfig.validate(&error, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidRange == error.code);
    QCOMPARE(error.fieldPath, QString("policy.maxToolRounds"));

    // provider.model 必填（非空）
    axon::Config modelConfig = axon::Config::deepSeekDefaults();
    modelConfig.provider.model.clear();
    QVERIFY(false == modelConfig.validate(&error, &warnings));
    QVERIFY(axon::ErrorCode::ConfigMissingKey == error.code);
    QCOMPARE(error.fieldPath, QString("provider.model"));
}

void TestConfig::validate_workspaceRoot_mustBeAbsolute()
{
    axon::Error error;
    QStringList warnings;

    // 相对路径非法：围栏不能靠"当前工作目录"猜
    axon::Config relativeConfig = axon::Config::deepSeekDefaults();
    relativeConfig.tools.workspaceRoot = QString("relative/workdir");
    QVERIFY(false == relativeConfig.validate(&error, &warnings));
    QVERIFY(axon::ErrorCode::ConfigInvalidWorkspaceRoot == error.code);
    QCOMPARE(error.fieldPath, QString("tools.workspaceRoot"));

    // 空串表示未配置：合法（文件/Shell 工具不可用，fail-closed）
    axon::Config emptyConfig = axon::Config::deepSeekDefaults();
    QVERIFY(emptyConfig.tools.workspaceRoot.isEmpty());
    QVERIFY(true == emptyConfig.validate(&error, &warnings));
}

void TestConfig::toJson_masksApiKey()
{
    axon::Config config = axon::Config::deepSeekDefaults();

    // 未配置密钥时输出空串（便于区分"没配"与"配了"）
    QVERIFY(config.provider.apiKey().isEmpty());
    QJsonObject json = config.toJson();
    QCOMPARE(json.value(QString("provider")).toObject().value(QString("apiKey")).toString(),
             QString(""));

    // 配置密钥后固定打码为 ***，且序列化文本里不出现原文
    config.provider.setApiKey(QString("sk-test-secret-0001"));
    json = config.toJson();
    QCOMPARE(json.value(QString("provider")).toObject().value(QString("apiKey")).toString(),
             QString("***"));

    const QByteArray serialized = QJsonDocument(json).toJson(QJsonDocument::Compact);
    QVERIFY(false == serialized.contains(QByteArray("sk-test-secret-0001")));
}

void TestConfig::toJson_containsConfigVersion()
{
    const axon::Config config = axon::Config::deepSeekDefaults();
    const QJsonObject json = config.toJson();

    // configVersion 是 JSON 字段（值对象不保留），当前支持版本为 1
    QCOMPARE(json.value(QString("configVersion")).toInt(), 1);

    const QJsonObject provider = json.value(QString("provider")).toObject();
    QCOMPARE(provider.value(QString("baseUrl")).toString(),
             QString("https://api.deepseek.com"));
    QCOMPARE(provider.value(QString("model")).toString(), QString("deepseek-flash"));

    const QJsonObject context = json.value(QString("context")).toObject();
    QCOMPARE(context.value(QString("keepRecentMessages")).toInt(), 8);

    const QJsonObject tools = json.value(QString("tools")).toObject();
    QVERIFY(false == tools.value(QString("shell")).toObject()
                          .value(QString("enabled")).toBool(true));
}

void TestConfig::toJson_roundTripsThroughFromJson()
{
    const axon::Config preset = axon::Config::deepSeekDefaults();
    const QJsonObject json = preset.toJson();

    axon::Config parsed;
    axon::Error error;
    QStringList warnings;
    QVERIFY(true == axon::Config::fromJson(json, &parsed, &error, &warnings));
    QVERIFY(false == error.isError());

    QCOMPARE(parsed.provider.type, preset.provider.type);
    QCOMPARE(parsed.provider.baseUrl, preset.provider.baseUrl);
    QCOMPARE(parsed.provider.model, preset.provider.model);
    QCOMPARE(parsed.provider.extraBody, preset.provider.extraBody);
    QCOMPARE(parsed.context.compressThresholdTokens, preset.context.compressThresholdTokens);
    QCOMPARE(parsed.tools.shell.envPassthrough, preset.tools.shell.envPassthrough);
    QCOMPARE(parsed.policy.maxToolRounds, preset.policy.maxToolRounds);
    QVERIFY(parsed.logging.level == preset.logging.level);
}

QTEST_GUILESS_MAIN(TestConfig)

#include "tst_config.moc"
