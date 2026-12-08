/**
 * @file   main.cpp
 * @brief  ToSoftware 示例：存量 C++/Qt 软件的最小侵入接入（注入配置 + 连信号）。
 *
 * 设计依据：docs/design_zh.md §6.1/§6.4、01 分册 §2.5/§3.2、04 分册 §2.5/§3.8。
 *
 * 演示目标（站在"存量软件"一侧）：
 * - `ExistingApp` 代表宿主**原本就有**的业务类：不继承 Axon 的任何类型、不包装 Request、
 *   不把它存进成员，只新增几个槽；接入改动 = 一次 `Client::create` + 4 条 `connect`；
 * - 配置由宿主自己读（缺省 `config.example.json`，argv[1] 可覆盖），密钥只从
 *   `provider.apiKeyEnv` 指向的环境变量读（见 common/ExampleConfig.h）；库不读文件、
 *   不读环境变量，符合 AGENTS.md §9 不变量 3；
 * - 事件循环仍然是宿主自己的 `QCoreApplication::exec()`：终态槽里退出，
 *   库不接管、不阻塞它；
 * - Request 终态后由库 `deleteLater()`，宿主**不 delete**；`Client` 晚于 `ExistingApp`
 *   析构（靠声明顺序保证），接收者先销毁时 Qt 自动断开连接，无需手写 disconnect；
 * - 配置里没有密钥时不发请求、给出中文提示并退出 0（"配置缺失不崩溃"）；
 *   真实调用失败按 `axon::Error` 打印并退出 1。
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

/// 缺省提问：模拟存量软件把用户输入原样交给助手（宿主自己决定问什么）
const char *const kDefaultPrompt = "用一句话说明你能为这个存量软件做什么。";

// ------------------------------ 退出码语义 ------------------------------
const int kExitOk = 0;        ///< 正常结束（finished），或"配置缺密钥"时的空跑
const int kExitFailed = 1;    ///< 配置读取/Client/会话/请求创建失败，或请求失败（failed）
const int kExitCancelled = 3; ///< 请求被取消（示例不主动取消，留作宿主扩展）

} // namespace

/**
 * @brief 宿主已有业务类的替身：不继承、不包装 Axon 类型，只声明自己的槽。
 *
 * 真实存量软件里这就是"原来就有的窗口/控制器"：接入只需在原有类上新增槽，
 * 不改继承体系、不改事件循环，也不把 Request 这类库对象存成成员变量。
 * 状态（已累积的正文、增量次数）全部由宿主自己持有，库不反向查询宿主。
 */
class ExistingApp : public QObject
{
    Q_OBJECT

public:
    /**
     * @brief 构造宿主对象。
     * @param[in,out] out 标准输出流（宿主自己的输出通道；示例不引入日志框架）
     * @param[in,out] err 标准错误流
     * @note 两个流归 main 所有，必须活过本对象（示例中都在 main 的栈上）。
     */
    ExistingApp(QTextStream *out, QTextStream *err)
        : m_out(out)
        , m_err(err)
    {
    }

    /**
     * @brief 已累积的正文（宿主自有的业务状态，不依赖库的中间对象）。
     * @return 到目前为止拼好的回复文本
     */
    QString answer() const
    {
        return m_answer;
    }

public slots:
    /**
     * @brief 收到正文增量：宿主把自己的状态拼起来（真实软件里是 append 到控件）。
     * @param[in] text 新增片段；值类型，可直接拷贝保存
     */
    void onAssistantDelta(const QString &text)
    {
        if (0 == m_deltaCount)
        {
            *m_out << "[宿主] 收到首个增量，开始累积……" << endl;
        }
        m_answer += text;
        ++m_deltaCount;
    }

    /**
     * @brief 成功终态：打印宿主侧结果并退出宿主事件循环。
     * @param[in] response 最终结果（值类型；终态后 Request 即将被库释放）
     * @note 宿主不保存 response 引用，只取需要的字段，避免持有库对象。
     */
    void onFinished(const axon::Response &response)
    {
        *m_out << endl;
        *m_out << "[宿主] 回复（" << m_answer.size() << " 字，增量 " << m_deltaCount
               << " 次）：" << endl;
        *m_out << m_answer << endl;
        *m_out << "[宿主] usage: prompt=" << response.usage.promptTokens
               << " completion=" << response.usage.completionTokens
               << " total=" << response.usage.totalTokens
               << "，工具往返=" << response.toolRounds << endl;
        m_out->flush();
        std::fflush(stdout);
        QCoreApplication::exit(kExitOk);
    }

    /**
     * @brief 失败终态：按 axon::Error 打印（消息已脱敏）并退出 1。
     * @param[in] error 错误值对象（中文 message 可直接展示；detail 只进日志）
     */
    void onFailed(const axon::Error &error)
    {
        *m_err << "[宿主] 请求失败：" << error.toString() << endl;
        m_err->flush();
        std::fflush(stderr);
        QCoreApplication::exit(kExitFailed);
    }

    /**
     * @brief 取消终态：取消不是错误，按"部分结果"收尾并退出 3。
     * @note 已发出的增量不可撤回，宿主把它当部分回复保留。
     */
    void onCancelled()
    {
        *m_out << endl;
        *m_out << "[宿主] 请求已取消，已累积 " << m_answer.size() << " 字（部分结果保留）" << endl;
        m_out->flush();
        std::fflush(stdout);
        QCoreApplication::exit(kExitCancelled);
    }

private:
    QTextStream *m_out;   ///< 标准输出（归 main 所有）
    QTextStream *m_err;   ///< 标准错误（归 main 所有）
    QString m_answer;     ///< 宿主自己累积的正文
    int m_deltaCount = 0; ///< 收到增量的次数（仅用于状态展示）
};

/**
 * @brief ToSoftware 示例入口。
 * @param[in] argc 参数个数
 * @param[in] argv argv[1]=配置文件路径（可选，缺省 config.example.json）
 * @return 0 = 正常结束或"无密钥空跑"；1 = 配置/创建/请求失败；3 = 被取消
 */
int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    QTextStream out(stdout);
    out.setCodec("UTF-8");
    QTextStream err(stderr);
    err.setCodec("UTF-8");

    // ---------------- 1) 宿主自己读配置（库不读文件、不读环境变量） ----------------
    QString configPath = QString::fromLocal8Bit(kDefaultConfigPath);
    if (argc > 1)
    {
        configPath = QString::fromLocal8Bit(argv[1]);
    }

    axon::Config config;
    QString configError;
    if (false == loadExampleConfig(configPath, &config, &configError))
    {
        err << "[example.tosoftware] 读取配置失败：" << configError << endl;
        err.flush();
        std::fflush(stderr);
        return kExitFailed;
    }
    applyEnvironmentOverrides(&config);

    // ---------------- 2) 一次性装配 Client（之后宿主只加 4 条 connect） ----------------
    // 声明顺序 = 析构逆序：client 先声明，existingApp 后声明，
    // 因此退出时 existingApp 先析构、client 后析构（Client 晚于宿主销毁）。
    axon::Error createError;
    QScopedPointer<axon::Client> client(axon::Client::create(config, nullptr, &createError));
    if (true == client.isNull())
    {
        err << "[example.tosoftware] 创建 Client 失败：" << createError.toString() << endl;
        err.flush();
        std::fflush(stderr);
        return kExitFailed;
    }

    ExistingApp existingApp(&out, &err);

    // ---------------- 3) 配置缺密钥：不发请求，中文提示后退出 0 ----------------
    // 这是"配置缺失不崩溃"：Client 已经创建成功，只是没有密钥，示例不发起真实请求。
    if (true == config.provider.apiKey().isEmpty())
    {
        const QString envName = config.provider.apiKeyEnv;
        out << "[example.tosoftware] 当前配置没有 API Key，跳过真实请求（不会崩溃）。" << endl;
        if (false == envName.isEmpty())
        {
            out << "[example.tosoftware] 需要真实对话请先设置环境变量：" << envName
                << "（密钥不写进 JSON）" << endl;
        }
        out.flush();
        std::fflush(stdout);
        return kExitOk;
    }

    axon::Session *session = client->createSession();
    if (nullptr == session)
    {
        err << "[example.tosoftware] 创建会话失败（Client 正在关闭或线程误用）" << endl;
        err.flush();
        std::fflush(stderr);
        return kExitFailed;
    }

    // ---------------- 4) send() 之后才 connect：这就是全部"接入代码" ----------------
    // 低侵入要点：不继承 Request、不包装、不轮询；started/toolCall* 不关心就不连。
    axon::Request *request = session->send(QString::fromUtf8(kDefaultPrompt));
    if (nullptr == request)
    {
        err << "[example.tosoftware] send() 返回空（空文本/Client 关闭/线程误用）" << endl;
        err.flush();
        std::fflush(stderr);
        return kExitFailed;
    }

    QObject::connect(request, &axon::Request::delta,
                     &existingApp, &ExistingApp::onAssistantDelta);
    QObject::connect(request, &axon::Request::finished,
                     &existingApp, &ExistingApp::onFinished);
    QObject::connect(request, &axon::Request::failed,
                     &existingApp, &ExistingApp::onFailed);
    QObject::connect(request, &axon::Request::cancelled,
                     &existingApp, &ExistingApp::onCancelled);

    // ---------------- 5) 宿主事件循环照常运行；退出码由终态槽写入 ----------------
    // 无需手写 disconnect：existingApp 先于 request/client 析构时 Qt 自动断开；
    // 请求终态后由库 deleteLater()，宿主不 delete、也不持有裸指针。
    const int exitCode = app.exec();
    out.flush();
    std::fflush(stdout);
    return exitCode;
}

// AUTOMOC：Q_OBJECT 写在 .cpp 内时，moc 产物为 main.moc（本目标已开 AUTOMOC，
// 见 lib/Example/ToSoftware/CMakeLists.txt），需在文件末尾显式 include。
#include "main.moc"
