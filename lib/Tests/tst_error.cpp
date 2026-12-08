/**
 * @file   tst_error.cpp
 * @brief  错误模型单元测试（单元层：无网络、无文件、无进程、毫秒级）。
 *
 * 覆盖范围（对应主文档 §10.2、01 分册 §3.4、02 §7.1、03 §3.3）：
 * - `Error` 的默认值、`isError()` 语义、值语义（拷贝）；
 * - `Error::toString()` 的格式（`code|message|fieldPath`）与**不泄漏 detail**；
 * - `ErrorCode` 清单完整且无重复数值（43 项，含 `NoError = 0`）；
 * - `Error` 的元类型声明（跨线程队列连接的先决条件，04 §1.6）。
 *
 * 约束：不联网、不读文件、不 sleep（全部同步断言）。
 * 未编译验证：仓库当前无 C++ 编译器与 Qt 套件，本文件尚未编译运行。
 */
#include <QtTest/QtTest>

#include <QtCore/QList>
#include <QtCore/QMetaType>
#include <QtCore/QSet>
#include <QtCore/QString>

#include <Axon/Error.h>

/**
 * @brief 错误模型测试类（QtTest）。
 *
 * 只测值对象本身；错误码到 HTTP/协议的映射由适配器测试覆盖（阶段 4 的 tst_sse /
 * 协议适配器用例），本文件不做网络或进程操作。
 */
class TestError : public QObject
{
    Q_OBJECT

private slots:
    /// 默认构造：NoError 且各字段为空/0/false
    void defaultError_isNoError();

    /// isError() 随 code 变化（NoError 之外都为 true）
    void isError_reflectsCode();

    /// toString() 的格式为 code|message|fieldPath
    void toString_formatsCodeMessageFieldPath();

    /// toString() 不包含 detail（detail 里的密钥等诊断信息不进日志行）
    void toString_doesNotLeakDetail();

    /// fieldPath 为空时仍以 code|message 开头
    void toString_prefixForEmptyFieldPath();

    /// ErrorCode 清单完整（43 项）且数值无重复
    void errorCodeInventory_isCompleteAndUnique();

    /// Error 的元类型已声明（Q_DECLARE_METATYPE）
    void metatype_isDeclared();

    /// 值语义：拷贝/赋值保留全部字段
    void copy_preservesFields();
};

void TestError::defaultError_isNoError()
{
    const axon::Error error;

    QVERIFY(axon::ErrorCode::NoError == error.code);
    QVERIFY(false == error.isError());
    QVERIFY(error.message.isEmpty());
    QVERIFY(error.detail.isEmpty());
    QVERIFY(error.fieldPath.isEmpty());
    QCOMPARE(error.httpStatus, 0);
    QCOMPARE(error.retryAfterMs, 0);
    QVERIFY(false == error.retryable);
}

void TestError::isError_reflectsCode()
{
    axon::Error error;

    error.code = axon::ErrorCode::AuthFailed;
    QVERIFY(true == error.isError());

    error.code = axon::ErrorCode::NoError;
    QVERIFY(false == error.isError());
}

void TestError::toString_formatsCodeMessageFieldPath()
{
    axon::Error error;
    error.code = axon::ErrorCode::ConfigMissingApiKey;
    error.message = QString("未设置 API Key");
    error.fieldPath = QString("provider.apiKey");

    // 01 §3.4：格式固定为 "code|message|fieldPath"，供日志使用；枚举打名称不打数字
    QCOMPARE(error.toString(),
             QString("ConfigMissingApiKey|未设置 API Key|provider.apiKey"));
}

void TestError::toString_doesNotLeakDetail()
{
    axon::Error error;
    error.code = axon::ErrorCode::AuthFailed;
    error.message = QString("鉴权失败");
    error.detail = QString("Authorization: Bearer sk-test-secret-0001");

    const QString text = error.toString();

    // detail 只进诊断，不进日志行；toString() 只拼 code|message|fieldPath
    QVERIFY(false == text.contains(QString("sk-test-secret-0001")));
    QVERIFY(false == text.contains(QString("Authorization")));
    QVERIFY(text.contains(QString("鉴权失败")));
}

void TestError::toString_prefixForEmptyFieldPath()
{
    axon::Error error;
    error.code = axon::ErrorCode::BadRequest;
    error.message = QString("参数错误");

    // 具体尾部是否保留空字段不作承诺；只要求 "code|message" 前缀可定位
    QVERIFY(error.toString().startsWith(QString("BadRequest|参数错误")));
}

void TestError::errorCodeInventory_isCompleteAndUnique()
{
    // 43 项：NoError + 配置 9 + 鉴权/请求 5 + 传输/协议 5 + 工具 19 + 使用方/内部 4
    // 增删枚举值必须同步 01 §3.4 与 02 §7.1 / 03 §3.3，因此本清单是"清单守卫"。
    const QList<axon::ErrorCode> codes = QList<axon::ErrorCode>()
        << axon::ErrorCode::NoError
        << axon::ErrorCode::ConfigUnsupportedVersion
        << axon::ErrorCode::ConfigInvalidType
        << axon::ErrorCode::ConfigInvalidValue
        << axon::ErrorCode::ConfigInvalidRange
        << axon::ErrorCode::ConfigMissingKey
        << axon::ErrorCode::ConfigInvalidWorkspaceRoot
        << axon::ErrorCode::ConfigUnknownProvider
        << axon::ErrorCode::ConfigMissingApiKey
        << axon::ErrorCode::ConfigInvalid
        << axon::ErrorCode::AuthFailed
        << axon::ErrorCode::QuotaExceeded
        << axon::ErrorCode::BadRequest
        << axon::ErrorCode::RateLimited
        << axon::ErrorCode::ServerError
        << axon::ErrorCode::NetworkError
        << axon::ErrorCode::Timeout
        << axon::ErrorCode::ParseError
        << axon::ErrorCode::StreamInterrupted
        << axon::ErrorCode::AbnormalFinish
        << axon::ErrorCode::ToolNotFound
        << axon::ErrorCode::ToolDisabled
        << axon::ErrorCode::ToolInvalidArguments
        << axon::ErrorCode::ToolPolicyDenied
        << axon::ErrorCode::ToolConfirmationDenied
        << axon::ErrorCode::ToolConfirmationTimeout
        << axon::ErrorCode::ToolPathInvalid
        << axon::ErrorCode::ToolPathOutsideWorkspace
        << axon::ErrorCode::ToolFileNotFound
        << axon::ErrorCode::ToolFileExists
        << axon::ErrorCode::ToolFileTooLarge
        << axon::ErrorCode::ToolEncodingUnsupported
        << axon::ErrorCode::ToolIoError
        << axon::ErrorCode::ToolTimeout
        << axon::ErrorCode::ToolCancelled
        << axon::ErrorCode::ToolExecutionFailed
        << axon::ErrorCode::ToolLoopExceeded
        << axon::ErrorCode::ToolAlreadyRegistered
        << axon::ErrorCode::ToolInvalidName
        << axon::ErrorCode::InvalidArgument
        << axon::ErrorCode::UnsupportedFeature
        << axon::ErrorCode::NotImplemented
        << axon::ErrorCode::InternalError;

    QCOMPARE(codes.size(), 43);

    // NoError 固定为 0（唯一承诺数值）；其余数值不对外承诺，但同一枚举内不得重复
    QCOMPARE(static_cast<int>(axon::ErrorCode::NoError), 0);

    QSet<int> uniqueValues;
    for (axon::ErrorCode code : codes) {
        uniqueValues.insert(static_cast<int>(code));
    }
    QCOMPARE(uniqueValues.size(), codes.size());
}

void TestError::metatype_isDeclared()
{
    // 公开头已 Q_DECLARE_METATYPE(axon::Error)；库在 Client::create 内统一注册（幂等），
    // 这里是使用方侧的等价注册（04 §1.6）。
    qRegisterMetaType<axon::Error>("axon::Error");

    QVERIFY(qMetaTypeId<axon::Error>() > 0);
    QVERIFY(QMetaType::type("axon::Error") != QMetaType::UnknownType);
}

void TestError::copy_preservesFields()
{
    axon::Error source;
    source.code = axon::ErrorCode::RateLimited;
    source.message = QString("触发限流");
    source.detail = QString("error.type=rate_limit_exceeded");
    source.fieldPath = QString("provider.baseUrl");
    source.httpStatus = 429;
    source.retryAfterMs = 1500;
    source.retryable = true;

    const axon::Error copy(source);
    QVERIFY(copy.code == source.code);
    QCOMPARE(copy.message, source.message);
    QCOMPARE(copy.detail, source.detail);
    QCOMPARE(copy.fieldPath, source.fieldPath);
    QCOMPARE(copy.httpStatus, source.httpStatus);
    QCOMPARE(copy.retryAfterMs, source.retryAfterMs);
    QVERIFY(copy.retryable == source.retryable);

    axon::Error assigned;
    assigned = source;
    QVERIFY(assigned.code == source.code);
    QCOMPARE(assigned.message, source.message);
    QVERIFY(assigned.retryable == source.retryable);
}

QTEST_GUILESS_MAIN(TestError)

#include "tst_error.moc"
