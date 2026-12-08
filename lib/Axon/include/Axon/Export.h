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
 * 导出判据与现状（N-01 裁决；与仓库中 13 个公开头的实际标注一致）：
 *
 * **判据**：类型含「库内 `.cpp` 定义的方法」或「需要跨库 RTTI / 多态」（vtable、typeinfo 必须跨 DLL 可见）时导出；
 * 纯 header-only 且不做跨库类型识别的类型**不导出**（导出宏对它们只有噪声，还会牵出 MSVC C4251 告警）。
 *
 * **当前加 `AXON_EXPORT` 的类型（9 个）+ 自由函数（1 个）**：
 *
 * | 头文件 | 类型 / 函数 | 导出理由 |
 * | --- | --- | --- |
 * | `Version.h` | `version()`（自由函数，非类型） | 库内 `.cpp` 定义；静态库展开为空不影响，动态库必须标 `AXON_EXPORT` 才能解析符号 |
 * | `Error.h` | `Error` | 值类型，但 `isError()` / `toString()` 在库内 `.cpp` 定义 |
 * | `Config.h` | `Config` | `deepSeekDefaults` / `fromJson` / `validate` / `toJson` 在库内 `.cpp` 定义 |
 * | `ProviderConfig.h` | `ProviderConfig` | `setApiKey` / `apiKey` / `toJson` 在库内 `.cpp` 定义 |
 * | `LlmProvider.h` | `ILlmSink` | 构造/析构在库内 `.cpp`；适配器跨 DLL 调用其虚函数 |
 * | `LlmProvider.h` | `LlmProvider` | 库外实现、核心域跨 DLL 多态调用；`dynamic_cast` 需要导出的 typeinfo |
 * | `Client.h` | `Client` | QObject 门面，全部方法在库内 `.cpp` 定义 |
 * | `Session.h` | `Session` | QObject，全部方法在库内 `.cpp` 定义 |
 * | `Request.h` | `Request` | QObject，全部方法在库内 `.cpp` 定义 |
 * | `Tool.h` | `ToolContext` | pimpl，构造/析构与访问器在库内 `.cpp` 定义（R-13） |
 *
 * **当前不导出**：
 * - `Types.h` 的纯值类型（`ToolCall` / `ToolSpec` / `ChatMessage` / `ChatRequest` / `TokenUsage` / `Response`、枚举）：
 *   成员与实现都在头内，无库内方法、无跨库类型识别需求。
 * - `ToolPolicy.h` 的 `ToolPolicy`、`Tool.h` 的 `ToolApprovalHandler` / `ToolApprovalReply`：纯虚接口/纯值类型，
 *   成员与实现都在头内，当前无库内定义方法。
 * - 注意：`Tool`（纯虚端口）当前**也未加**导出——虚拟调用按 vtable 偏移即可工作，不依赖导出；
 *   若将来需要跨 DLL `dynamic_cast< Tool * >` / `typeid`，那时再补（口径归 03 分册与评审）。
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
