/**
 * @file   main.cpp
 * @brief  Chat 示例：流式对话（配置装载 → Client → Session → Request → 信号）。
 *
 * 设计依据：docs/design_zh.md §6.1/§6.4、01 分册 §2.5/§3.2、04 分册 §2.5/§3.8。
 *
 * 演示要点（只读公开 API：`<Axon/...>` 13 个头 + example 自己的装配头）：
 * - 配置由 example 维护：argv[1] 指向 JSON（缺省 `config.example.json`），
 *   密钥只从 `provider.apiKeyEnv` 指向的环境变量读取（见 common/ExampleConfig.h）；
 * - `Client::create` → `createSession` → `send()`；`send()` 返回后**才** connect，
 *   验证 `started` 经事件队列投递（R-6：不丢、且不在 send() 栈内发射）；
 * - 流式：`delta` 直接写 stdout 并 `fflush`，保证管道/重定向时实时可见；
 * - 终态唯一：`finished` / `failed` / `cancelled` 三者至多一个触发退出；
 * - 生命周期：`Client` 在 `Session`/`Request` 之后析构，且析构发生在事件循环退出之后。
 *
 * 未编译验证（仓库无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <cstdio>

#include <QtCore/QCoreApplication>
#include <QtCore/QScopedPointer>
#include <QtCore/QString>
#include <QtCore/QTextStream>

#include <Axon/Client.h>
#include <Axon/Config.h>
#include <Axon/Error.h>
#include <Axon/Request.h>
#include <Axon/Session.h>
#include <Axon/Types.h>

#include "ExampleConfig.h"

namespace {

/// 缺省配置文件（相对当前工作目录；与 README 的运行示例一致）
const char *const kDefaultConfigPath = "config.example.json";

/// 缺省提问（无需 argv[2] 即可跑通的最小示例）
const char *const kDefaultPrompt = "用一句话介绍你自己。";

// ------------------------------ 退出码语义 ------------------------------
const int kExitOk = 0;            ///< 正常结束（收到 finished）
const int kExitSetup = 1;         ///< 配置装载或 Client/Session/Request 创建失败
const int kExitRequestFailed = 2; ///< 请求失败（failed，error 已打印）
const int kExitCancelled = 3;     ///< 请求被取消（本示例不主动取消，留作宿主扩展）
const int kExitLoopError = 4;     ///< 事件循环提前退出且未收到任何终态

/// 把中文错误写到 stderr 并立即刷新（示例不做日志框架）
void printError(QTextStream &err, const QString &module, const QString &message)
{
    err << "[" << module << "] " << message << endl;
    err.flush();
    std::fflush(stderr);
}

} // namespace

/**
 * @brief Chat 示例入口。
 * @param[in] argc 参数个数
 * @param[in] argv argv[1]=配置文件路径（可选）、argv[2]=提问（可选）
 * @return 见 kExitOk～kExitLoopError 的退出码语义
 */
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    QTextStream out(stdout);
    out.setCodec("UTF-8");
    QTextStream err(stderr);
    err.setCodec("UTF-8");

    // ---------------- 1) 参数与配置（example 负责 I/O，库不读文件/环境变量） ----------------
    QString configPath = QString::fromLocal8Bit(kDefaultConfigPath);
    if (argc > 1)
    {
        configPath = QString::fromLocal8Bit(argv[1]);
    }
    QString prompt = QString::fromLocal8Bit(kDefaultPrompt);
    if (argc > 2)
    {
        prompt = QString::fromLocal8Bit(argv[2]);
    }

    axon::Config config;
    QString configError;
    if (false == loadExampleConfig(configPath, &config, &configError))
    {
        printError(err, QString("example.chat"), QString("读取配置失败：") + configError);
        return kExitSetup;
    }
    applyEnvironmentOverrides(&config);

    // ---------------- 2) 创建 Client（失败时打印 Error::toString 并退出 1） ----------------
    axon::Error createError;
    QScopedPointer<axon::Client> client(axon::Client::create(config, nullptr, &createError));
    if (true == client.isNull())
    {
        printError(err, QString("example.chat"),
                   QString("创建 Client 失败：") + createError.toString());
        return kExitSetup;
    }

    axon::Session *session = client->createSession();
    if (nullptr == session)
    {
        printError(err, QString("example.chat"), QString("创建会话失败（Client 正在关闭或线程误用）"));
        return kExitSetup;
    }

    // ---------------- 3) 发起请求；先 send() 再 connect（R-6 队列投递不丢 started） ----------------
    axon::Request *request = session->send(prompt);
    if (nullptr == request)
    {
        printError(err, QString("example.chat"), QString("send() 返回空（空文本/Client 关闭/线程误用）"));
        return kExitSetup;
    }

    int exitCode = kExitLoopError;  ///< 事件循环退出后的最终退出码（终态槽内改写）

    QObject::connect(request, &axon::Request::started, &app, [&out]()
    {
        out << "[started] 请求已开始（经事件队列投递，send() 返回后 connect 也不会丢）" << endl;
        out.flush();
    });

    QObject::connect(request, &axon::Request::delta, &app, [&out](const QString &text)
    {
        // 流式增量：直接写 stdout 并两重刷新（QTextStream 缓冲 + stdio 缓冲）
        out << text;
        out.flush();
        std::fflush(stdout);
    });

    QObject::connect(request, &axon::Request::finished, &app,
                     [&out, &exitCode, &app](const axon::Response &response)
    {
        out << endl;
        out << "[finished] promptTokens=" << response.usage.promptTokens
            << " completionTokens=" << response.usage.completionTokens
            << " totalTokens=" << response.usage.totalTokens
            << " toolRounds=" << response.toolRounds << endl;
        out.flush();
        exitCode = kExitOk;
        app.quit();
    });

    QObject::connect(request, &axon::Request::failed, &app,
                     [&err, &exitCode, &app](const axon::Error &error)
    {
        printError(err, QString("example.chat"), QString("请求失败：") + error.toString());
        exitCode = kExitRequestFailed;
        app.quit();
    });

    QObject::connect(request, &axon::Request::cancelled, &app, [&out, &exitCode, &app]()
    {
        out << endl << "[cancelled] 请求已取消（未得到完整回复）" << endl;
        out.flush();
        exitCode = kExitCancelled;
        app.quit();
    });

    // ---------------- 4) 事件循环收尾（终态后 quit）；Client 最后析构 ----------------
    const int loopCode = app.exec();
    out.flush();
    std::fflush(stdout);
    if (0 != loopCode)
    {
        printError(err, QString("example.chat"),
                   QString("事件循环异常退出：%1").arg(loopCode));
        return (kExitOk == exitCode) ? kExitLoopError : exitCode;
    }
    // client 在此作用域末尾析构：其子对象 Session/Request 随 Client 统一拆除（Request 已终态）
    return exitCode;
}
