/**
 * @file   FakeHttpTransport.h
 * @brief  测试用假传输：把脚本化的 HTTP 响应按**可控分片**喂给协议适配器，全程不联网。
 *
 * 依据：02 分册 §8.2。用途是锁住解析层（SSE 分帧、UTF-8 边界、错误映射），
 * 让阶段 3/4 的测试不需要 socket、不需要 Qt 网络线程。
 *
 * **阶段 4 落地说明**：本文件依赖内部端口头 `src/adapter/net/IHttpTransport.h`
 * （定义 `HttpRequestSpec` / `IHttpSink` / `IHttpTransport`，02 分册 §8.2）。
 * 该头属于实现阶段产物，阶段 3 只落测试代码、**不编译**；路径按仓库相对位置给出，
 * 阶段 4 落地后无需改本文件。
 *
 * 约束：
 * - 本类只用于测试，不属于公开 API（不在 `include/Axon/`，不承诺 ABI）。
 * - 不引入 QtNetwork：网络错误码用下面的枚举常量表达，取值与 `QNetworkReply::NetworkError` 对齐。
 * - 同一时刻可排多个请求，但**一次只投递一步**（`QTimer(0)` 驱动），顺序确定、不阻塞事件循环。
 * - `abort()` 只记录并停止后续投递，**不回调 sink**：取消终态由 provider 自己产生（02 分册 §7.4）。
 */
#ifndef AXON_TESTS_FAKEHTTPTRANSPORT_H
#define AXON_TESTS_FAKEHTTPTRANSPORT_H

#include <QtCore/QByteArray>
#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QObject>
#include <QtCore/QQueue>
#include <QtCore/QString>
#include <QtCore/QTimer>

// 阶段 4 落地：内部端口头由实现阶段创建（02 分册 §8.2）。
// 该头提供：struct HttpRequestSpec、class IHttpSink、class IHttpTransport。
#include "../../Axon/src/adapter/net/IHttpTransport.h"

namespace axon {
namespace testing {

/// 假传输使用的网络错误码（取值与 `QNetworkReply::NetworkError` 对齐，避免测试引入 QtNetwork）
enum FakeNetworkError
{
    FakeNoError = 0,                   ///< 正常结束
    FakeRemoteHostClosedError = 2,     ///< 对端提前关闭（半途断流）
    FakeHostNotFoundError = 3,         ///< DNS 失败
    FakeTimeoutError = 4,              ///< 超时
    FakeOperationCanceledError = 5     ///< 被取消（本假件在 abort 时不回调，仅用于文档对齐）
};

/**
 * @brief 一次脚本化响应：状态行 + 响应头 + 按序投递的原始字节块。
 *
 * 分片由调用方决定（可以把同一份 SSE 载荷切成 1 字节、3 字节或任意偏移），
 * 这正是"跨 TCP 包 / 跨 UTF-8 字符"用例的注入点（P-04、P-19）。
 */
struct FakeResponse
{
    int status = 200;                     ///< HTTP 状态码；非 200 时不投递 SSE（适配器读错误体）
    QMap<QString, QString> headers;       ///< 响应头（`Content-Type`、`Retry-After` 等）
    QList<QByteArray> chunks;             ///< 按顺序投递的字节块；可为空（只回状态码与头）
    int networkError = 0;                 ///< 0 = 正常；非 0 = 投递完 chunks 后上报该网络错误
    bool finishAfterChunks = true;        ///< false = 投递完 chunks 后**不再回调**（模拟服务端静默）

    /// 便捷构造：整块 SSE 载荷，一次投递
    static FakeResponse sseFromPayload(const QByteArray &payload)
    {
        FakeResponse response;
        response.headers.insert(QString("Content-Type"), QString("text/event-stream"));
        response.chunks.append(payload);
        return response;
    }
};

/**
 * @brief `IHttpTransport` 的测试实现：脚本化响应 + 可控分片 + 请求记录。
 *
 * 线程：必须在**创建它的线程**（测试主线程）使用；`QTimer(0)` 与 sink 回调都在该线程。
 * 所有权：本类不拥有 `IHttpSink`（由被测 provider 持有），也不负责它的销毁。
 */
class FakeHttpTransport : public QObject, public IHttpTransport
{
public:
    /**
     * @brief 构造假传输。
     * @param pParent 父对象；允许为 `nullptr`（测试里通常留在栈上）。
     */
    explicit FakeHttpTransport(QObject *pParent = nullptr);

    /// 析构：停止定时器并丢弃未投递的脚本（不回调 sink）。
    ~FakeHttpTransport() override;

    /**
     * @brief 追加一份脚本化响应（FIFO）。
     * @param response 响应脚本；分片顺序即投递顺序。
     * @note `post()` 时若队列为空，则只记录请求、不回调（等同静默），便于测超时。
     */
    void enqueueResponse(const FakeResponse &response);

    /**
     * @brief 静默模式：只记录请求，绝不回调 sink（测空闲超时 / 取消兜底）。
     * @param silent true = 静默。
     */
    void setSilent(bool silent);

    /// 当前是否静默模式。
    bool isSilent() const;

    /**
     * @brief 发起请求（实现 `IHttpTransport`）。
     * @param spec  请求快照（存副本，供断言 URL/头/体）。
     * @param pSink 回调目标；本类不拥有、不销毁。
     * @return 请求标识（自 1 递增）；被静默或脚本为空时仍返回有效 id。
     */
    quint64 post(const HttpRequestSpec &spec, IHttpSink *pSink) override;

    /**
     * @brief 中止请求（实现 `IHttpTransport`）。
     * @param id 请求标识；未知 id 只记录（幂等）。
     * @note 只停止后续投递、不回调 sink：取消终态由 provider 自行产生（02 §7.4）。
     */
    void abort(quint64 id) override;

    /// 已记录的请求快照（按发出顺序）
    QList<HttpRequestSpec> requests() const;

    /// 已发出的请求数
    int requestCount() const;

    /// 是否至少发出过一个请求
    bool hasRequest() const;

    /**
     * @brief 最近一次请求的快照。
     * @return 副本；`hasRequest()` 为 false 时返回默认构造值。
     */
    HttpRequestSpec lastRequest() const;

    /// 被 `abort()` 的请求标识（按调用顺序）
    QList<quint64> abortedIds() const;

    /// 指定请求的脚本是否已投递完毕（含结束/网络错误上报）
    bool isDeliveryFinished(quint64 id) const;

    /// 所有已发出请求的脚本是否都已投递完毕
    bool allDeliveriesFinished() const;

    /// 清空请求记录、脚本与在途投递（不影响已发出的 id 计数）
    void clear();

private:
    /// 在途投递的状态
    struct Delivery
    {
        FakeResponse response;         ///< 本请求的脚本
        IHttpSink *pSink = nullptr;    ///< 回调目标（不拥有）；abort 后置空
        int chunkIndex = 0;            ///< 下一块下标
        bool headersSent = false;      ///< 是否已回调 onHeaders
        bool finished = false;         ///< 是否已结束（含 abort）
    };

    /// 调度下一步（若已有在途请求且定时器空闲）
    void scheduleNext();

    /// 定时器回调：投递一步（头 / 一块 / 结束）后继续调度
    void deliverNextStep();

    QList<FakeResponse> m_responses;              ///< 待消费的脚本队列
    QList<HttpRequestSpec> m_requests;            ///< 已发出请求的快照
    QHash<quint64, Delivery> m_deliveries;        ///< 在途投递（key = 请求 id）
    QQueue<quint64> m_pending;                    ///< 待投递的请求 id（FIFO）
    QList<quint64> m_aborted;                     ///< 被 abort 的 id
    QTimer m_timer;                               ///< 单次触发的投递泵（interval 0，不阻塞）
    quint64 m_nextId = 1;                         ///< 下一个请求 id
    bool m_silent = false;                        ///< 静默模式开关
};

} // namespace testing
} // namespace axon

#endif // AXON_TESTS_FAKEHTTPTRANSPORT_H
