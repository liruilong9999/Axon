# Axon

> Axon，表示**轴突**。
>
> 神经元的轴突负责把信号从胞体传递到远端。本库做的事正是如此：把 AI 的信号传递到老软件已有的各个功能模块里。
>
> 当需要为已有 C++/Qt 软件增加 AI 功能，可以尝试。

## 一、能力

> 阶段 2 已落盘接口骨架（13 个公开头 + pimpl 桩 + CMake + 守卫），但**尚无实现**：下表能力仍为**规划中**，全部结论"未编译验证"。

| 能力 | 说明 | 状态 |
| --- | --- | --- |
| 非流式请求 | 发起请求并一次性拿到完整回复 | 设计完成，待实现 |
| 流式请求 | 增量返回结果（16 ms / 8 KiB 合并），边生成边展示 | 设计完成，待实现 |
| 工具调用 | 注册/注销工具、启用/禁用；内置 OS 识别、文件读、文件写、Shell（默认全关） | 设计完成，待实现 |
| 上下文管理 | 消息窗口配置、按阈值触发上下文压缩 | 设计完成，待实现 |
| 多后端 | 默认 DeepSeek（OpenAI 兼容）；v1 内置协议族仅 OpenAI 兼容，其他接口通过实现 `LlmProvider` 接入 | 设计完成，待实现 |

设计取向：

- **低侵入**：以独立库的形式接入存量项目，不要求改造现有架构；只需"注入配置 + 连信号"。
- **前端无关**：核心只依赖 Qt Core（Qt Network 仅出现在 `.cpp`），界面部分完全由使用方决定。
- **六边形架构**：核心域零 I/O，端口/适配器隔离协议与工具；换后端不改核心域。
- **流式与非流式同源**：共用请求组装、解析与终态逻辑，避免维护两套路径。

## 二、环境与依赖

- 目标平台：**Qt 5.12.6 及以上、C++11**（不引入 C++14/17 特性）。
- 构建套件（启用构建时）：**VS 2026（MSVC v145）+ Qt 5.14.2 `msvc2017_64` 预编译包**（按 cpp-qt-style 口径）；qmake 暂不承诺。
- 依赖模块：Qt Core（公开头只依赖它）；Qt Network 仅在库内部实现使用，使用方无需在公开面接触。
- 构建系统：CMake 最低 3.16（qmake 暂不承诺）。
- **当前仓库无编译环境：所有构建结论均为"未编译验证"**，有编译环境后以真实构建验证（阶段 3 起）。
- 许可：Apache-2.0。

## 三、目录结构

```txt
Axon/
├─ README.md                项目入口
├─ AGENTS.md                项目事实、规则、高风险区（开发者与 AI 代理先读）
├─ LICENSE                  Apache-2.0
├─ docs/
│  ├─ design_zh.md          **主设计文档（阶段 2 的开工依据）**
│  ├─ design/               设计分册（架构 / 协议 / 工具配置 / Qt 异步）
│  │  ├─ 01-architecture_zh.md
│  │  ├─ 02-protocol_zh.md
│  │  ├─ 03-tools-config_zh.md
│  │  └─ 04-qt-async_zh.md
│  ├─ Axon_zh.md            本文件
│  └─ api_zh.md             API 索引（阶段 2 已按 13 个公开头回填）
└─ lib/                     可构建的库工程
   ├─ CMakeLists.txt        构建入口（阶段 2 已落盘，未编译验证）
   ├─ Axon.pro              qmake 入口（占位，暂不承诺）
   ├─ .clang-format         代码格式
   ├─ .editorconfig         编辑器约定
   ├─ .gitignore            忽略规则
   ├─ build/                构建输出（不入库）
   ├─ Axon/                 库本体（include/Axon 公开头 + src 私有实现）
   ├─ Example/              使用示例（Chat/Tool/ToSoftware/Harness）
   └─ Tests/                单元测试
```

命名与编码约定：

- 源码统一 UTF-8（无 BOM）、LF 换行，格式以 `lib/.clang-format` 为准，编译加 `/utf-8`。
- 对外公开类型统一放在 `axon` 命名空间；字符串统一 `QString`，禁止 `QStringLiteral`。
- 公开头文件尽量少引用外部库：只允许 QtCore，且必须自包含；实现细节留在 `.cpp`（pimpl）。

## 四、模块划分

- **核心域**：`Client` 用例编排、`Session` 对话状态、`Request` 生命周期与终态、工具调用循环、上下文压缩。零 I/O。
- **协议适配**：OpenAI 兼容（默认 DeepSeek）请求组装、SSE 增量解析、`tool_calls` 聚合、错误码映射。
- **工具系统**：`Tool` 端口、内置 4 个工具、启用/禁用、工作目录围栏、危险命令策略、宿主确认。
- **异步与线程**：信号槽事件出口、无网络线程（QNAM 在 Client 线程）、每 Client 一个工具线程池、流式合并。
- **配置与公共定义**：`Config` 值对象（example 读文件后注入）、`Error` 错误模型、消息/响应值类型。

更细的模块说明见 [`lib/Axon/README.md`](../lib/Axon/README.md) 与[主设计文档](design_zh.md)。

## 五、使用方法（规划）

1. 由 example/应用侧读取配置文件与环境变量，构造 `axon::Config`（密钥经 `setApiKey()` 注入，库不读文件/环境变量）。
2. `axon::Client::create(config, parent, &error)` 创建客户端；失败按 `error.message` 提示。
3. 按需启用工具（默认全关）；需要高危操作确认时注册 `ToolApprovalHandler`。
4. `Session::send(...)` 发起请求，连接 `delta` / `finished` / `failed` / `cancelled` 信号。
5. 请求终态后 `Request` 自动释放；客户端随 Qt 父子关系析构。

签名级 API 草案、配置 JSON 示例与最小接入片段见[主设计文档](design_zh.md)第 3、6、9 章。

## 六、状态与路线图

- [x] 仓库初始化、文档与目录约定
- [x] 阶段 1：设计文档（主文档 + 四份分册）——已评审通过
- [x] 阶段 2 骨架：13 个公开头 + pimpl 桩 + CMake（含安装导出）+ 守卫（已评审；未编译验证）
- [ ] 阶段 3：Tests（QtTest、假件、三层兜底）
- [x] 阶段 4：实现（协议、工具、线程、核心域）（已评审；未编译验证）
- [x] 阶段 5：Example（Chat / Tool / ToSoftware / Harness）（已评审；未编译验证）

每个阶段结束先独立评审再提交；阶段 2–5 在上一阶段评审通过后规划。

## 七、待定事项

- 流式合并参数（16 ms / 8 KiB）是否开放为配置——阶段 4 实测后决定。
- 上下文压缩的具体裁剪算法——阶段 4。
- 是否提供同步封装（`Axon/Sync.h`）——出现 CLI/脚本使用方时再评估。
- 动态库 ABI 承诺是否收紧（值类型 pimpl 化）——取决于交付形态。
- 重试封装是否内置——当前只给 `retryable` / `retryAfterMs`，库默认不重试。

已定事项（不再待定）：目标后端与协议（OpenAI 兼容，默认 DeepSeek）、构建系统（CMake 为主，qmake 不承诺）、异步模型（Qt 信号槽 + 队列投递，无网络线程）、默认模型（`deepseek-flash`，`deepseek-chat` 为历史别名）。
