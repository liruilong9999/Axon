/**
 * @file   Version.h
 * @brief  Axon 版本号：编译期宏（AXON_VERSION_*）与运行期查询（axon::version()）。
 *
 * 设计依据：docs/design_zh.md §3.1、01 分册 §5.4。
 * 编译期宏用于条件编译与"头文件与库版本不一致"的静态检查；
 * 运行期函数用于诊断输出与使用方的能力探测。
 *
 * 版本策略（01 分册 §5.4）：同一主版本内 ABI 尽力保持；值类型不承诺跨版本二进制兼容。
 */
#ifndef AXON_VERSION_H
#define AXON_VERSION_H

#include <QtCore/QString>

#include <Axon/Export.h>

/// 主版本号（不兼容变更时递增）
#define AXON_VERSION_MAJOR 0

/// 次版本号（向后兼容地新增能力时递增）
#define AXON_VERSION_MINOR 1

/// 修订号（缺陷修复时递增）
#define AXON_VERSION_PATCH 0

/// 版本字符串（形如 "0.1.0"），供日志与界面直接展示。
#define AXON_VERSION_STR "0.1.0"

/// 紧凑数字版本：`(主 << 16) | (次 << 8) | 修订`，便于大小比较与运行期校验。
#define AXON_VERSION ((AXON_VERSION_MAJOR << 16) | (AXON_VERSION_MINOR << 8) | AXON_VERSION_PATCH)

namespace axon {

/**
 * @brief 返回库的运行期版本字符串（形如 "0.1.0"）。
 *
 * 与编译期宏 `AXON_VERSION_STR` 对应；两者不一致说明头文件与二进制库版本不匹配。
 * @return 版本字符串；调用方持有返回值副本，生命周期与普通 QString 相同。
 * @note 实现位于库内 `.cpp`（阶段 4）；无共享可变状态，可在任意线程调用。
 * @see AXON_VERSION_STR、AXON_VERSION
 */
AXON_EXPORT QString version();

} // namespace axon

#endif // AXON_VERSION_H
