/**
 * @file   IHttpTransport.h
 * @brief  内部端口：HTTP 传输抽象（`IHttpTransport` / `IHttpSink` / `HttpRequestSpec`）。
 *
 * 设计依据：02 分册 §8.2（内部端口与假传输）、02 分册 §十（文件清单）、
 * 主文档 §2.3（分层依赖）、01 分册 §5.5（适配器互不引用）。
 *
 * 定位：
 * - 这是**私有端口**，只放 `src/adapter/net/`，不进 `include/Axon/`，不对外承诺 ABI；
 *   公开可插拔点仍然只有 `axon::LlmProvider` 一个。
 * - 协议适配器（`src/adapter/protocol/`）只依赖本端口，不认识 QtNetwork；
 *   唯一 include QtNetwork 的地方是 `QtNetworkTransport.*`（AGENTS.md §4 公共头边界）。
 * - 本头**只依赖 QtCore**（QUrl / QMap / QByteArray / QString / quint64），
 *   因此测试可以在不链接网络类型的情况下替换传输（`Tests/fake/FakeHttpTransport.*`）。
 *
 * 回调时序（传输实现必须保证，假件与 QtNetwork 实现都遵守）：
 * 1. 先 `onHeaders(status, headers)` **一次**（可能是状态 0：连接失败前没有任何响应头）；
 * 2. 再 `onData(chunk)` 零到多次，顺序与线上字节顺序一致（分片边界任意，可切在 UTF-8 字符中间）；
 * 3. 最后 `onFinished(networkError)` **一次**；`networkError == 0` 表示正常结束，
 *    非 0 取值与 `QNetworkReply::NetworkError` 数值对齐（端口不引入 QtNetwork 类型）。
 *
 * 线程与生命周期：
 * - 传输实现绑定**创建它的线程**（Client 线程）；`post` / `abort` 与该线程的 sink 回调都在同一线程。
 * - 传输**不拥有** `IHttpSink`（由被测适配器持有），也不负责销毁；`abort()` 之后不得再回调该 sink。
 * - 适配器必须在 `sendChat` 返回前完成本次校验，`post()` 是唯一真正发起请求的地方。
 */
#ifndef AXON_IHTTPTRANSPORT_H
#define AXON_IHTTPTRANSPORT_H

#include <QtCore/QByteArray>
#include <QtCore/QMap>
#include <QtCore/QString>
#include <QtCore/QUrl>
#include <QtCore/QtGlobal>

namespace axon {

/**
 * @brief 一次 HTTP 请求的快照（值语义，传输实现只读）。
 *
 * 字段刻意保持最小：协议适配器已经把所有"该不该发、发什么头"的决策做完，
 * 传输层只负责把这份快照发出去，不做鉴权、不拼路径、不改请求体。
 */
struct HttpRequestSpec
{
    /// 完整请求 URL（含 scheme / host / port / path；查询串由 baseUrl 决定，通常为空）
    QUrl url;

    /// 请求头（键值均为字符串）；已包含 `Content-Type`、`Authorization` 等全部头
    QMap<QString, QString> headers;

    /// 请求体（`QJsonDocument::Compact` 序列化后的字节；非流式与流式相同）
    QByteArray body;
};

/**
 * @brief 传输向协议适配器回报响应的回调接口（由适配器实现，传输调用）。
 *
 * 实现方需要自行保证回调期间不抛异常穿透（异常会被 Qt 的事件循环吞掉并终止进程）。
 * 本接口不继承 QObject：它只做回调，不需要信号槽，也避免测试假件被迫带 moc。
 */
class IHttpSink
{
public:
    /**
     * @brief 析构：纯虚接口，允许内联（与被调用方同库编译，不涉及跨 DLL 销毁）。
     */
    virtual ~IHttpSink() {}

    /**
     * @brief 响应头已到达（每个请求至多一次）。
     * @param status  HTTP 状态码；0 表示尚未拿到任何 HTTP 响应（连接失败/超时前）
     * @param headers 响应头（键按服务端原样大小写保留；查询请大小写不敏感）
     */
    virtual void onHeaders(int status, const QMap<QString, QString> &headers) = 0;

    /**
     * @brief 响应体字节（可任意分片，可切在 UTF-8 字符或 `data:` 关键字中间）。
     * @param chunk 本次新增的原始字节；长度可能为 1 字节，也可能是一次完整的 SSE 载荷
     */
    virtual void onData(const QByteArray &chunk) = 0;

    /**
     * @brief 传输结束（正常或失败）。
     * @param networkError 0 = 正常结束；非 0 与 `QNetworkReply::NetworkError` 数值对齐
     *                     （2 对端关闭、3 主机不可达、4 超时、5 被取消）
     */
    virtual void onFinished(int networkError) = 0;
};

/**
 * @brief 内部 HTTP 传输端口（可以替换为假件：测试全程不联网）。
 *
 * 所有权：实现由组合根创建（生产环境是 `QtNetworkTransport`），生命周期必须长于
 * 使用它的协议适配器；适配器析构时若仍有在途请求，应先 `abort` 并丢弃事件。
 */
class IHttpTransport
{
public:
    /**
     * @brief 析构：纯虚接口，允许内联。
     * @note 实现须在析构时终止所有在途请求，且**不再回调**任何 sink。
     */
    virtual ~IHttpTransport() {}

    /**
     * @brief 发起请求（异步：立即返回，结果经 sink 回调）。
     * @param spec  请求快照（实现可保存副本，供测试断言 URL/头/体）
     * @param pSink 回调目标；**不拥有**，不得为空
     * @return 请求标识（> 0，用于 `abort`）；返回 0 表示实现拒绝受理（适配器按失败处理）
     */
    virtual quint64 post(const HttpRequestSpec &spec, IHttpSink *pSink) = 0;

    /**
     * @brief 中止请求（幂等：未知或已结束的 id 为空操作）。
     * @param id `post` 返回的请求标识
     * @note 只负责断开连接与停止投递；取消终态由协议适配器自己产生（02 分册 §7.4）。
     */
    virtual void abort(quint64 id) = 0;
};

} // namespace axon

#endif // AXON_IHTTPTRANSPORT_H
