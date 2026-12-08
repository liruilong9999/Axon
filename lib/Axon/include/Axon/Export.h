/**
 * @file   Export.h
 * @brief  Axon 公开符号的导出宏（AXON_EXPORT）。
 *
 * 设计依据：docs/design_zh.md §3.1、01 分册 §5.4、§9.2。
 * 库默认构建为**静态库**；开启 `-DAXON_SHARED=ON` 或 `BUILD_SHARED_LIBS=ON`
 * 时构建动态库，由 CMake 注入下列开关（使用方通常不需要自己定义）：
 *
 * | 宏 | 由谁定义 | 含义 |
 * | --- | --- | --- |
 * | `AXON_SHARED`         | CMake **PUBLIC**（仅动态库模式） | 动态库模式；未定义即静态库（默认） |
 * | `AXON_BUILDING_LIBRARY` | CMake **PRIVATE**（构建 Axon 自身时） | 当前正在编译库本体，展开为导出 |
 * | `AXON_STATIC`         | 可显式定义（优先级最高） | 强制静态模式，便于特殊构建或排障 |
 *
 * 非 Windows 平台由 Qt 的 `Q_DECL_EXPORT` / `Q_DECL_IMPORT` 展开为
 * `__attribute__((visibility("default")))`，配合 `-fvisibility=hidden`
 * 实现「默认隐藏、仅导出标注符号」（01 分册 §5.4）。
 *
 * 哪些类型要加 AXON_EXPORT（m-14 裁决）：
 * - **要加**：① 有方法在库内 `.cpp` 定义的类型——动态库模式下使用方需要 `dllimport` 才能解析到符号；
 *   ② 需要跨库 **RTTI / 多态**的类型——`dynamic_cast`、`typeid`、虚调用跨 DLL 边界时 vtable/typeinfo 必须导出。
 *   本库当前三个：`ProviderConfig`（`setApiKey`/`apiKey`/`toJson` 在 `.cpp`）、
 *   `ILlmSink` 与 `LlmProvider`（库外实现、跨库多态）。
 * - **不加**：纯 header-only 值类型（成员与实现都在头内，如 `Types.h` / `Error.h` 的值类型）。
 *   对它们加导出只有噪声，还会牵出 MSVC C4251 一类告警；动态库模式下使用方照样能内联构造与复制。
 */
#ifndef AXON_EXPORT_H
#define AXON_EXPORT_H

#include <QtCore/QtGlobal>

/// 公开导出宏：动态库模式下展开为 `Q_DECL_EXPORT` / `Q_DECL_IMPORT`，静态库（默认）与其他平台均展开为空。
#if defined(AXON_STATIC) || !defined(AXON_SHARED)
#  define AXON_EXPORT
#elif defined(AXON_BUILDING_LIBRARY)
#  define AXON_EXPORT Q_DECL_EXPORT
#else
#  define AXON_EXPORT Q_DECL_IMPORT
#endif

#endif // AXON_EXPORT_H
