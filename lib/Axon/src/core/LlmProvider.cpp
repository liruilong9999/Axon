/**
 * @file   LlmProvider.cpp
 * @brief  `axon::ILlmSink` 的类外构造/析构定义（`LlmProvider.h` 只做声明）。
 *
 * 设计依据：02 分册 §2.1/§2.3、04 分册 §3.4、主文档 §3.4。
 *
 * 为什么需要本文件：`ILlmSink` 声明了 `explicit ILlmSink(QObject *)` 与 `~ILlmSink()`，
 * 但**没有内联体**（构造函数要跨 DLL 导出、析构是虚函数，二进制定位必须在库内）。
 * `Q_OBJECT` 的元对象由 CMake AUTOMOC 从 `LlmProvider.h` 生成，本文件只写定义。
 *
 * 线程与生命周期：
 * - 构造**不**做任何全局注册（元类型注册集中在 `Client::create`/`createWithProvider`，
 *   04 分册 §1.6）；构造位置即归属线程（Client 线程）。
 * - 析构不 emit、不断开外部连接：使用方须保证没有在途请求（见 `LlmProvider.h` 注释）。
 *
 * 本文件**未编译验证**（仓库当前无 C++/Qt 套件，见 AGENTS.md §3.1）。
 */
#include <Axon/LlmProvider.h>

namespace axon {

// 构造：仅转发父对象；不做全局注册、不创建定时器（骨架契约）
ILlmSink::ILlmSink(QObject *pParent)
    : QObject(pParent)
{
}

// 析构：定义在库内，保证跨 DLL 删除派生类时走本库的 vtable/typeinfo
ILlmSink::~ILlmSink() = default;

} // namespace axon
