# Axon

Axon（轴突）是一个为存量 C++/Qt 软件接入 AI 能力的库：把 AI 的信号传递到已有软件的各功能模块里。

- 低侵入，可作为独立库接入现有工程
- 核心依赖 Qt Core 与 Qt Network（HTTP/SSE），不依赖界面模块
- 界面层由使用方自行决定
- 同时覆盖流式与非流式请求
- 提供工具注册/注销与上下文配置能力

> 项目处于早期规划阶段，接口与目录可能调整。

## 文档

- [中文文档](docs/Axon_zh.md)
- [API 契约（待补）](docs/api_zh.md)
- [库模块说明](lib/Axon/README.md)

## 环境

- Qt 5.12.6 及以上（Core、Network 模块）
- MSVC 2017（首选）
- C++11 及以上

## 构建

构建入口在 `lib/`：CMake 使用 `lib/CMakeLists.txt`，qmake 使用 `lib/Axon.pro`；两者目前均为空占位，内容待补。输出目录放在 `lib/build/`（已忽略）。

## 许可

[Apache-2.0](LICENSE)
