/**
 * @file   Version.cpp
 * @brief  `axon::version()` 实现：返回与 `Version.h` 编译期宏一致的版本串。
 *
 * 设计依据：01 分册 §5.4、docs/design_zh.md §3.1。
 * 版本号的**唯一来源**是 `Axon/Version.h` 的 `AXON_VERSION_*` 宏；这里只复用
 * `AXON_VERSION_STR`，不手写第二份字面量，避免"头文件与二进制库版本不一致"却无人发现。
 * 无共享可变状态，可在任意线程调用（与 `Version.h` 注释一致）。
 */
#include <Axon/Version.h>

namespace axon {

QString version()
{
    return QString(AXON_VERSION_STR);
}

} // namespace axon
