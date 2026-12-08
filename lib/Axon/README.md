# Axon 库

Axon 库本体，负责把 AI 能力接入业务模块。

## 设计约束

- **头文件少引用库**：公开头文件尽量只做前置声明，依赖留在 `.cpp`（impl）中。
- **依赖面**：仅使用 Qt Core 与 Qt Network（HTTP/SSE），不引入 Widgets/Quick 与第三方网络库。
- **流式与非流式同源**：两类请求共用请求组装与响应解析，不写两套代码。
- **工具管理**：提供工具的注册与注销，供模型调用。
- **公共定义集中**：上下文配置、压缩阈值配置等结构体统一放在公共头文件中。

## 当前布局（阶段 2：接口骨架）

```txt
lib/Axon/
├─ CMakeLists.txt                    目标 Axon / Axon::Axon、安装导出、守卫挂载
├─ cmake/CheckPublicHeaders.cmake    公开头与分层守卫脚本（AxonGuards 与 CTest 共用）
├─ include/Axon/                     13 个公开头（仅 QtCore，详见 docs/api_zh.md）
└─ src/core/                         阶段 2 桩：Client/Session/Request/ToolContext 的 .cpp
   └─ private/                       对应的 *_p.h（pimpl 定义，不安装）
```

类名与 13 头清单已定稿（主文档 §3.1/§11.1、01 分册 §3.1）：`Client`/`Session`/`Request` 走 pimpl，
端口 `LlmProvider`/`Tool` 为纯虚接口，值类型集中在 `Types.h`/`Error.h`/`Config.h`/`ProviderConfig.h`/`ToolPolicy.h`。
阶段 4 再补 `src/composition/`、`src/adapter/**`、`src/internal/**`（协议、工具、线程与日志实现）。

**状态**：只有接口声明与桩实现（构造/析构/空返回），**未编译验证**（仓库无 C++ 编译器与 Qt 套件）；
返工修复后待阶段 2 复评。
