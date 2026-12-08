/**
 * @file   ExampleConfig.cpp
 * @brief  示例侧配置装载实现：文件 + JSON + 库内纯转换 + 环境变量密钥注入。
 *
 * 设计依据：docs/design_zh.md §6.1/§6.4、01 分册 §2.5、02 分册 §4.3、03 分册 §6.1。
 *
 * 边界：本文件是 example 的应用侧代码（允许 I/O）；库内保持零 I/O、无全局配置。
 * 密钥只从环境变量读取并写入值对象，不打印、不落盘（AGENTS.md §9 不变量 3）。
 *
 * 未编译验证（仓库无 C++/Qt 套件）。
 */
#include "ExampleConfig.h"

#include <QtCore/QByteArray>
#include <QtCore/QDebug>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonParseError>
#include <QtCore/QStringList>
#include <QtCore/QtGlobal>

namespace {

/// 日志前缀的模块名（example 侧；库内日志模块由 AxonLog 负责）
const char *const kModule = "example.config";

/**
 * @brief 以 `[example.config] 中文描述` 格式打印日志。
 * @param level   日志级别（只传 Debug/Info/Warning/Critical）
 * @param message 中文描述（调用方保证已脱敏）
 */
void logMessage(QtMsgType level, const QString &message)
{
    const QString line = QString("[%1] %2").arg(QString::fromLatin1(kModule), message);
    switch (level)
    {
    // 调试级（本文件当前不用，保留完整映射便于后续示例复用）
    case QtDebugMsg:
        qDebug().noquote() << line;
        break;
    // 信息级：配置装载成功、密钥注入来源等
    case QtInfoMsg:
        qInfo().noquote() << line;
        break;
    // 告警级：未知字段、空围栏、环境变量缺失等
    case QtWarningMsg:
        qWarning().noquote() << line;
        break;
    // 严重级（含 Fatal，本文件不用）：不静默
    case QtCriticalMsg:
    case QtFatalMsg:
    default:
        qCritical().noquote() << line;
        break;
    }
}

/**
 * @brief 打印并清空配置装载过程中的告警（去重后逐条输出）。
 * @param[in,out] warnings 来自 `Config::fromJson` / `Config::validate` 的告警列表
 */
void printWarnings(QStringList *warnings)
{
    if (nullptr == warnings)
    {
        return;
    }
    warnings->removeDuplicates();
    for (int index = 0; index < warnings->size(); ++index)
    {
        logMessage(QtWarningMsg, warnings->at(index));
    }
    warnings->clear();
}

/**
 * @brief 把库返回的字段级错误拼成中文消息。
 * @param[in] error 库返回的错误值对象（message 已脱敏）
 * @return 形如 `provider.model：provider.model 必填...`（`fieldPath` 为空时用 `<root>`）
 */
QString describeError(const axon::Error &error)
{
    const QString path = error.fieldPath.isEmpty() ? QString("<root>") : error.fieldPath;
    return QString("%1：%2").arg(path, error.message);
}

} // namespace

bool loadExampleConfig(const QString &path, axon::Config *out, QString *errorMessage)
{
    // 出参是编程约定：为空直接失败，不写任何半成品
    if (nullptr == out)
    {
        if (nullptr != errorMessage)
        {
            *errorMessage = QString("配置输出参数 out 为空");
        }
        return false;
    }
    if (true == path.isEmpty())
    {
        if (nullptr != errorMessage)
        {
            *errorMessage = QString("配置文件路径为空");
        }
        return false;
    }

    QFile file(path);  ///< 示例配置文件（example 侧唯一读文件的地方）
    if (false == file.open(QIODevice::ReadOnly))
    {
        if (nullptr != errorMessage)
        {
            *errorMessage = QString("无法打开配置文件 %1：%2").arg(path, file.errorString());
        }
        return false;
    }
    const QByteArray content = file.readAll();  ///< 文件原始字节（UTF-8）
    file.close();

    QJsonParseError parseError;  ///< JSON 语法错误
    const QJsonDocument document = QJsonDocument::fromJson(content, &parseError);
    if (QJsonParseError::NoError != parseError.error)
    {
        if (nullptr != errorMessage)
        {
            *errorMessage = QString("配置文件 %1 不是合法 JSON（偏移 %2）：%3")
                                .arg(path)
                                .arg(parseError.offset)
                                .arg(parseError.errorString());
        }
        return false;
    }
    if (false == document.isObject())
    {
        if (nullptr != errorMessage)
        {
            *errorMessage = QString("配置文件 %1 的根节点必须是 JSON 对象").arg(path);
        }
        return false;
    }

    axon::Config config;   ///< 解析结果（fromJson 以 deepSeekDefaults() 打底）
    axon::Error error;     ///< 库返回的字段级错误
    QStringList warnings;  ///< 非致命告警（未知字段、空围栏等）
    if (false == axon::Config::fromJson(document.object(), &config, &error, &warnings))
    {
        if (nullptr != errorMessage)
        {
            *errorMessage = QString("配置字段非法（%1）").arg(describeError(error));
        }
        return false;
    }
    // fromJson 内部已校验一次；这里再显式校验，保证"手工改过的配置"也走同一口径
    if (false == config.validate(&error, &warnings))
    {
        if (nullptr != errorMessage)
        {
            *errorMessage = QString("配置校验失败（%1）").arg(describeError(error));
        }
        return false;
    }

    printWarnings(&warnings);
    *out = config;
    return true;
}

void applyEnvironmentOverrides(axon::Config *config)
{
    if (nullptr == config)
    {
        return;
    }

    const QString variableName = config->provider.apiKeyEnv;  ///< 密钥环境变量名（配置提供）
    if (true == variableName.isEmpty())
    {
        logMessage(QtWarningMsg, QString("provider.apiKeyEnv 为空，跳过密钥注入"));
        return;
    }

    const QByteArray key = qgetenv(variableName.toUtf8().constData());  ///< 环境变量原文（不打印）
    if (true == key.isEmpty())
    {
        logMessage(QtWarningMsg,
                   QString("环境变量 %1 未设置，跳过密钥注入（首次请求将报 ConfigMissingApiKey）")
                       .arg(variableName));
        return;
    }

    config->provider.setApiKey(QString::fromUtf8(key));
    // 只提示来源变量名，绝不打印密钥内容（R-3）
    logMessage(QtInfoMsg, QString("已从环境变量 %1 注入 API Key").arg(variableName));
}
