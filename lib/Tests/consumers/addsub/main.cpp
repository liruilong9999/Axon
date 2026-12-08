/**
 * @file   main.cpp
 * @brief  A9 消费者样例（add_subdirectory 集成）：只用公开头构造并校验默认配置。
 *
 * 目的：验证"注入配置"这条最小链路能编译链接（静态库依赖传播见主文档 §9.2/§9.4）。
 * 本样例不发起网络请求、不读写文件，也不打印任何密钥（默认密钥为空）。
 *
 * 未编译验证：仓库当前无 C++ 编译器与 Qt 套件，本文件尚未编译运行。
 */
#include <QtCore/QCoreApplication>
#include <QtCore/QDebug>
#include <QtCore/QStringList>

#include <Axon/Axon.h>

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    // 推荐路径：先取 DeepSeek 预设，再按需覆盖（裸 Config{} 不是预设）
    const axon::Config config = axon::Config::deepSeekDefaults();

    axon::Error error;
    QStringList warnings;
    if (false == config.validate(&error, &warnings)) {
        qCritical() << "配置校验失败：" << error.toString();
        return 1;
    }

    qInfo() << "Axon" << axon::version()
            << "后端" << config.provider.baseUrl
            << "模型" << config.provider.model;
    return 0;
}
