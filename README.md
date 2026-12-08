# Axon

Axon（轴突）是一个为存量 C++/Qt 软件接入 AI 能力的库：把 AI 的信号传递到已有软件的各功能模块里。

- 低侵入：可作为独立库接入现有工程，只需"注入配置 + 连信号"
- 六边形架构：核心域零 I/O，端口/适配器隔离协议与工具；默认 DeepSeek（OpenAI 兼容），其他接口通过实现 `LlmProvider` 接入
- 公开头文件只依赖 Qt Core（依赖 Qt Network 的实现细节留在 `.cpp`）
- 内置工具（操作系统识别、文件读、文件写、Shell），默认全关、可启用/禁用
- 流式与非流式同源；异步事件（信号槽）驱动

> **当前状态**：阶段 1 设计已完成并**通过独立评审**；阶段 2 的接口骨架已落盘（13 个公开头、核心域 pimpl 桩、CMake 构建与安装导出、公开头/分层守卫），**没有实现代码、未编译验证**（仓库无编译器与 Qt 套件）。签名级接口以主设计文档与头文件为准。

## 文档

- [主设计文档](docs/design_zh.md)（阶段 2 的开工依据：签名级 API、配置 JSON、异步与线程、测试策略、验收标准）
- 设计分册：[01 架构与 API](docs/design/01-architecture_zh.md)、[02 协议适配](docs/design/02-protocol_zh.md)、[03 工具与配置](docs/design/03-tools-config_zh.md)、[04 Qt 异步与线程](docs/design/04-qt-async_zh.md)
- [中文说明（目录/路线图）](docs/Axon_zh.md)
- [API 索引](docs/api_zh.md)（阶段 2 已按 13 个公开头回填，签名以头文件为准）
- [AGENTS.md](AGENTS.md)（项目事实、编码规范、承重墙/高风险区、变更预算）

## 环境

- 目标平台：**Qt 5.12.6 及以上、C++11**
- 构建套件（启用构建时）：VS 2026（MSVC v145）+ Qt 5.14.2 `msvc2017_64`
- 依赖：Qt Core（公开头仅它）；Qt Network（库内部）
- 许可：[Apache-2.0](LICENSE)

## 构建（未编译验证）

构建入口在 `lib/`：CMake 使用 `lib/CMakeLists.txt`（阶段 2 已落盘：目标 `Axon`/`Axon::Axon`、安装导出、公开头与分层守卫；**最低 CMake 3.16**），qmake 入口 `lib/Axon.pro` 为占位、暂不承诺。输出目录放在 `lib/build/`（已忽略）。

```powershell
$env:QT_DIR = "C:\Qt\Qt5.14.2\5.14.2\msvc2017_64\lib\cmake\Qt5"
cmake -G "Visual Studio 18 2026" -A x64 -S lib -B lib/build
cmake --build lib/build --config Debug -- /m
```

**当前仓库无编译环境**，以上命令为阶段 2 起的草案，构建结果一律标注"未编译验证"。

## 目录

```txt
Axon/
├─ AGENTS.md   项目事实与开发规则（先读）
├─ README.md   本文件
├─ docs/       主设计文档 + 四份分册 + 中文说明
└─ lib/        Axon 库、Tests、Example（构建入口 lib/CMakeLists.txt）
```

## 路线图

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| 1 | 设计文档（主文档 + 四份分册） | 完成，已评审 |
| 2 | 接口骨架（13 公开头、pimpl 桩、CMake、守卫） | 完成，已评审（未编译验证） |
| 3 | Tests（QtTest、假件、三层兜底） | 完成，已评审（未编译验证） |
| 4 | 实现（协议、工具、线程、核心域） | 完成，已评审（未编译验证） |
| 5 | Example（Chat / Tool / ToSoftware / Harness） | 完成，已评审（未编译验证） |

## 许可

[Apache-2.0](LICENSE)
