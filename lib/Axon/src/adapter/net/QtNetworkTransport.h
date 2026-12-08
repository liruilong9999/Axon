/**
 * @file   QtNetworkTransport.h
 * @brief  生产用 HTTP 传输：`IHttpTransport` 的 QtNetwork 实现（库内唯一碰 QtNetwork 的入口）。
 *
 * 设计依据：02 分册 §3.1（端点/鉴权/重定向/压缩）、§7.2（传输错误归类）、
 * §7.3（连接超时）、§8.2（端口说明）、主文档 §2.3（QtNetwork 只在 `.cpp` 与私有头）。
 *
 * 约束：
 * - 本头**不进** `include/Axon/`，只被组合根（`src/composition/`）与内部代码包含；
 *   协议适配器不认识 QtNetwork（分层守卫会检查）。
 * - 不读配置、不读环境变量：连接超时等参数由构造参数传入（值语义快照）。
 * - 不手动设 `Accept-Encoding`（交给 Qt 透明解压，02 §3.1）；不跟随重定向
 *   （避免 `Authorization` 被跨主机转发；3xx 由适配器映射成"检查 baseUrl"的请求错误）。
 * - 不做重试：`maxRetries` 字段保留但 v1 不实现重试循环（MIN-08）。
 *
 * 线程：必须在**创建它的线程**（Client 线程）调用 `post` / `abort`；回调也在该线程，
 * 因此协议适配器不需要跨线程编组。
 */
#ifndef AXON_QTNETWORKTRANSPORT_H
#define AXON_QTNETWORKTRANSPORT_H

#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QTimer>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include "IHttpTransport.h"

namespace axon {

/**
 * @brief `IHttpTransport` 的 QtNetwork 实现（QNetworkAccessManager + HTTP/1.1）。
 *
 * 生命周期：构造于 Client 线程，与 Client 同寿命（组合根持有）。析构时终止所有在途回复，
 * 并保证**不再回调** sink（02 §2.3 销毁顺序）。
 *
 * 计时职责（t54 裁决）：
 * - 本类的 `connectTimeoutMs` 只是 **TCP 级前置守卫**（"连响应头都没收到"的兜底）；
 * - `sendChat` 起至收到响应头的**权威计时在协议适配器**（同一配置值，先于 `post()` 起表）；
 * - `requestTimeoutMs` 是核心域的整轮超时，本类**不消费**。详见构造函数注释。
 */
class QtNetworkTransport : public QObject, public IHttpTransport
{
public:
    /**
     * @brief 构造传输。
     * @param connectTimeoutMs TCP 级前置守卫（毫秒；`<= 0` 表示不设）：只在**尚未收到任何响应头**时
     *        兜底结束请求，按 `TimeoutError`（数值 4）回调，由适配器映射 `Timeout(detail=connect)`。
     * @param pParent          父对象；允许为 `nullptr`（由组合根显式持有）
     * @note 不创建线程、不打开网络连接：`QNetworkAccessManager` 是惰性的。
     * @note **计时职责边界（02 §7.3、t54 裁决）**："sendChat 起至收到响应头"的**权威计时在协议适配器**
     *       （同一 `connectTimeoutMs`，在 `sendChat()` 内先于 `post()` 起表）。本类的同名定时器只作
     *       TCP 级兜底，不替代该语义：若两者都开启，通常由适配器先到，随后适配器 `abort()`
     *       会把本类定时器一并拆掉；即使本类先到，适配器也按同一 `detail=connect` 收口，
     *       不会出现第二个终态。
     * @note `requestTimeoutMs` 是核心域的整轮超时（含工具循环），本类与适配器都**不消费**。
     */
    explicit QtNetworkTransport(int connectTimeoutMs = 10000, QObject *pParent = nullptr);

    /// 析构：终止所有在途回复并停止连接超时定时器（不回调 sink）。
    ~QtNetworkTransport() override;

    /**
     * @brief 发起 POST 请求（实现 `IHttpTransport`）。
     * @param spec  请求快照（URL / 头 / 体原样使用）
     * @param pSink 回调目标；为空时返回 0（拒绝受理）
     * @return 请求标识（自 1 递增）；请求对象无法构造时返回 0
     */
    quint64 post(const HttpRequestSpec &spec, IHttpSink *pSink) override;

    /**
     * @brief 中止请求（实现 `IHttpTransport`）：断开信号、`abort()` 回复、释放资源。
     * @param id 请求标识；未知 id 为空操作（幂等）
     * @note 之后该请求不会再回调 sink。
     */
    void abort(quint64 id) override;

private:
    /**
     * @brief 在途请求的状态。
     */
    struct Pending
    {
        QNetworkReply *pReply = nullptr;   ///< 回复对象（本类拥有，结束/中止时 deleteLater）
        IHttpSink *pSink = nullptr;        ///< 回调目标（不拥有）；中止后置空
        QTimer *pConnectTimer = nullptr;   ///< 连接超时定时器（子对象，收到响应头后释放）
        bool headersSent = false;          ///< 是否已回调 `onHeaders`（每请求仅一次）
    };

    /**
     * @brief 首次拿到响应头时回调 `onHeaders`（`metaDataChanged` / `readyRead` / `finished` 都可能触发）。
     * @param id 请求标识
     * @note 先复制状态与头副本再回调：sink 可能重入（立即 abort 或再发一个请求）。
     */
    void sendHeaders(quint64 id);

    /**
     * @brief 连接超时命中：中止回复并按超时错误结束（`TimeoutError` 数值，适配器映射 `detail=connect`）。
     * @param id 请求标识
     */
    void onConnectTimeout(quint64 id);

    /**
     * @brief 释放一个在途请求：断开信号、停止定时器、`abort()` 回复并延迟销毁。
     * @param id 请求标识；未知 id 为空操作
     */
    void drop(quint64 id);

    QNetworkAccessManager m_manager;          ///< 网络访问管理器（本类拥有，同线程创建）
    QHash<quint64, Pending> m_pending;        ///< 在途请求（key = 请求标识）
    int m_connectTimeoutMs;                   ///< TCP 级前置守卫（毫秒；`<= 0` 表示不设；权威计时在适配器）
    quint64 m_nextId;                         ///< 下一个请求标识
};

} // namespace axon

#endif // AXON_QTNETWORKTRANSPORT_H
