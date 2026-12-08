/**
 * @file   main.cpp
 * @brief  A9 消费者样例（find_package(Axon 0.1) 集成）：只用公开头构造并校验配置。
 *
 * 目的：验证安装导出后"版本约束 + 目标 Axon::Axon"可用（含静态库把
 * `$<LINK_ONLY:Qt5::Network>` 传播给消费者，主文档 §9.2/§9.4）。
 * 本样例不发起网络请求、不读写文件。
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

    // 直接调用库内实现的函数（Config::deepSeekDefaults/validate），确保链接到 Axon
    const axon::Config config = axon::Config::deepSeekDefaults();

    axon::Error error;
    QStringList warnings;
    if (false == config.validate(&error, &warnings)) {
        qCritical() << "配置校验失败：" << error.toString();
        return 1;
    }

    qInfo() << "Axon" << axon::version()
            << "安装导出消费成功，默认模型" << config.provider.model;
    return 0;
}
