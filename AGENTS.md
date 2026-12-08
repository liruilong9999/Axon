# AGENTS.md

本文件面向所有在本仓库工作的开发者与 AI 代理：先读它，再读 [docs/design_zh.md](docs/design_zh.md)。

## 1. 项目是什么

**Axon（轴突）**：一个让存量 C++/Qt 软件低侵入接入大模型（默认 DeepSeek，OpenAI 兼容接口）的 Qt5 库。

- 定位：可独立接入的库，不做 UI、不做应用框架；接入方只需"注入一份配置 + 连几个信号"。
- 关键能力：非流式/流式对话、工具调用（内置操作系统识别/文件读/文件写/Shell 执行，默认全关）、上下文压缩、异步事件。
- 硬边界：**公开头文件只依赖 QtCore**；库内零全局状态（不读文件、不读环境变量、无单例）；不引入第三方依赖。

**当前状态（阶段 3 Tests 已评审通过）**：13 个公开头（仅 QtCore）、核心域 pimpl 桩（Client/Session/Request/ToolContext）、CMake 构建与安装导出骨架、公开头/分层守卫脚本均已就位；9 个 QtTest 目标（config/error/sse/request_state/async/tools_file/tools_shell/tool_policy/approval）与 4 个假件（FakeHttpTransport/FakeLlmProvider/FakeTool/FakeApprovalHandler）覆盖 02 §8.3 P 矩阵、03 §8.3 T 矩阵、04 §8.3 A 矩阵，延后仅 T-26 的 Client 级日志断言（依赖阶段 4 `AxonLog`）；**没有业务实现、未编译验证**（仓库无 C++ 编译器与 Qt 套件）。进入阶段 4（实现）→ 5（Example）。

## 2. 仓库结构

```txt
Axon/
├─ AGENTS.md                 本文件：项目事实、规则、高风险区
├─ README.md                 项目入口
├─ LICENSE                   Apache-2.0
├─ docs/
│  ├─ design_zh.md           **主设计文档（阶段 2 的开工依据）**
│  ├─ design/
│  │  ├─ 01-architecture_zh.md    架构、公共 API、集成、仅 QtCore
│  │  ├─ 02-protocol_zh.md        OpenAI/DeepSeek 协议、SSE、错误映射
│  │  ├─ 03-tools-config_zh.md    工具清单、启用禁用、安全、配置字段
│  │  └─ 04-qt-async_zh.md        信号、线程、流式合并、生命周期
│  ├─ Axon_zh.md            中文说明（历史文档，目录/路线图随设计更新）
│  └─ api_zh.md             API 索引（阶段 2 已按 13 个公开头回填）
└─ lib/                      可构建工程（qmake 入口为占位）
   ├─ CMakeLists.txt         构建入口（阶段 2 已落盘；未编译验证）
   ├─ Axon.pro               qmake 占位（不承诺支持）
   ├─ Axon/                  库本体（include/Axon 公开头 + src 私有实现）
   ├─ Tests/                 单元测试（QtTest，阶段 3）
   └─ Example/               示例（Chat / Tool / ToSoftware / Harness，阶段 5）
```

阶段 2 的完整文件清单见 [design_zh.md §11.1](docs/design_zh.md)。

## 3. 构建与测试

### 3.1 工具链口径（唯一口径）

| 项 | 值 |
| --- | --- |
| 目标平台 | **Qt 5.12.6+、C++11**（宿主工程可能更低，不得用 C++14/17 特性） |
| 构建套件（启用构建时） | **VS 2026（MSVC v145）+ Qt 5.14.2 `msvc2017_64` 预编译包** |
| Qt 套件路径 | `C:\Qt\Qt5.14.2\5.14.2\msvc2017_64`；`QT_DIR` 指向其 `lib\cmake\Qt5` |
| 生成器 | `Visual Studio 18 2026` + `-A x64` |
| CMake | 最低 **3.16**；顶层判断用 `CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR`（不用 3.21 的 `PROJECT_IS_TOP_LEVEL`） |
| 编码 | UTF-8 无 BOM；MSVC `/utf-8` |

**当前仓库无编译环境，全部构建结论必须标注"未编译验证"**，不得声称构建通过。停止使用"首选 MSVC 2017"之类的旧口径。

### 3.2 命令（阶段 2 起可用，当前为草案）

```powershell
$env:QT_DIR = "C:\Qt\Qt5.14.2\5.14.2\msvc2017_64\lib\cmake\Qt5"
cmake -G "Visual Studio 18 2026" -A x64 -S lib -B lib/build
cmake --build lib/build --config Debug -- /m
```

测试（阶段 3 起；`ctest --test-dir` 需 CMake 3.20，本项目最低 3.16，故先 `cd`）：在 `lib/build` 下执行 `ctest -C Debug --output-on-failure`。

守卫（阶段 2 起，随测试一起跑）：公开头仅 QtCore / 自包含 / 分层扫描 / 禁用符号扫描，见 [design_zh.md §10.3](docs/design_zh.md)。

## 4. 承重墙与高风险区域

以下位置的改动必须**先评审、后修改**，且必须带测试。它们是"改错就会静默损坏数据或引入不可复现 bug"的地方。

| 区域 | 文件（阶段 2 后的预期路径） | 为什么是高危 | 必须保住的约束 |
| --- | --- | --- | --- |
| **协议流式解析** | `src/adapter/protocol/SseParser.*`、`OpenAiCompatibleProvider.*` | 跨 TCP 分片、UTF-8 截断、注释/空行/[DONE]/断流、坏帧容忍，改一行就可能乱码或丢字 | 字节缓冲、行级解码、单帧坏不杀流、连续 3 帧失败才 `ParseError`、**未分帧缓冲与单事件均 ≤ 1 MiB** |
| **工具执行安全** | `src/adapter/tools/PathGuard.*`、`ShellCommandGuard.*`、`ToolPolicyImpl.*` | 路径穿越、符号链接逃逸、命令注入（Shell 只接受单一 `command` 字符串经系统 shell 执行，注入是固有风险）、密钥经环境变量泄漏 | 围栏 canonical 校验、拒绝符号链接、默认全关、fail-closed、环境变量白名单、输出/超时上限 |
| **异步生命周期** | `src/core/private/Request_p.*`、`Client_p.*`、`src/internal/ThreadCheck.*` | 终态双发、悬空指针、跨线程碰 QObject、析构卡死 | 终态唯一 + 单一收口 + `deleteLater`；`started` 经事件队列投递、不在 `send()` 栈内发；事件只经 `invokeMethod(context, lambda, Queued)`；Client 线程固定；析构有界等待 |
| **公共头边界** | `lib/Axon/include/Axon/**` | 一旦混入 QtNetwork/QProcess/STL，Qt5 使用方会被迫链接网络模块或产生 ABI 冲突 | 公开头仅 QtCore、自包含、pimpl、无 STL 类型、无 `QStringLiteral` |
| **错误与脱敏** | `src/core/Error.cpp`、`src/internal/AxonLog.*` | 密钥/绝对路径/命令原文进日志或错误消息 | 不打印密钥与请求头；URL 只打 scheme+host+path；错误体截断脱敏 |

## 5. 修改前必须做影响域分析

任何改动（含文档改签名、改默认值）前，按下面清单写出结论，写进提交说明或 PR 描述：

1. **签名/字段**：是否改变公开头？是否改 `Config`/`Error`/`ChatMessage` 等值类型布局（ABI/源码兼容影响）？
2. **默认值**：是否改工具默认开关、超时、模型名？会影响所有接入方的行为，必须同步 `Config::deepSeekDefaults()`、示例配置与文档口径表。
3. **线程**：是否引入新的线程、定时器、阻塞调用？是否违反"无网络线程、只有工具线程池"？
4. **状态机**：是否新增终态路径？必须更新状态机、单一收口函数、A-01～A-17 用例。
5. **安全**：是否放宽围栏/环境变量/危险命令规则？必须补 T-17/T-23/T-26 类用例并在文档写明残余风险。
6. **依赖**：是否新增 include 或第三方库？公开头新增 Qt 模块引用直接判定不合规。
7. **测试**：三层兜底是否齐全——当前功能的测试、关联功能的回测、业务闭环（Harness 离线跑通）。
8. **文档**：`docs/design_zh.md`、相关分册、`docs/Axon_zh.md`、README 是否需要同步。

## 6. 变更预算（边界）

**允许修改**：与本次任务直接相关的源码、头文件、测试、CMake 与文档；主设计文档中对应章节。

**禁止**：

- 顺手重构（改命名、拆文件、换写法、调格式）——即便看起来更好；另开任务。
- 改其他人的设计分册（`docs/design/0*.md`）——只能读；需要变更时由汇总/评审裁决后，在对应阶段统一改。
- 改公开 API 形态而不改主设计文档与分册。
- 引入第三方依赖、Qt 网络之外的模块、`QtConcurrent`。
- 在公开头出现 QtNetwork/QProcess/QThread/STL 类型/`QStringLiteral`。
- 无测试地修改第 4 节的高风险区域。
- 执行 `git` 提交/推送（由队长统一处理）；设计阶段禁止编译。

## 7. 开发与评审分离

- **禁止自审**：实现者不得给自己的实现/设计打通过；评审必须由不同成员执行（阶段 1 的评审人是 reviewer）。
- 评审结论三档：通过（pass）/ 需修改（needs_revision，列 Blocker/Major/Minor + 位置 + 修法）/ 拒绝（reject）。
- 存在 Blocker/Major 时任务必须失败并回退，不允许"带病通过"。
- 每个阶段结束先评审、再提交；阶段 2–5 需在上一阶段评审通过后规划。

## 8. 编码与文档规范（摘要）

- 代码：Qt5 + C++11；类大驼峰、函数小驼峰、成员 `m_`/`m_p`（pimpl 指针按 `Q_DECLARE_PRIVATE` 惯例用 `d_ptr`）、文件名大驼峰；`if`/`for` 必须大括号；指针判空显式 `nullptr == p`；常量在左侧；新式 `connect`；字符串统一 `QString`（**禁止 `QStringLiteral`**）。
- 注释：Doxygen 风格 + 中文；public/protected/private 接口、类、文件、成员变量、分支、关键调用都要有注释。
- 日志：中文、`[模块] 中文描述`、禁用 silent fail、脱敏。
- 文档：中文；流程图用 Mermaid 且图中文字为中文；专业术语首次出现带英文括号。
- 编译器警示：`/utf-8`；不引入未使用告警。

## 9. 关键不变量（改任何代码都不能破）

1. 公开头仅 QtCore，且自包含。
2. 核心域零 I/O（不碰网络/文件/进程/环境变量）。
3. 配置来自外部值对象，库内无全局配置、无单例、不读文件/环境变量。
4. 一次请求终态唯一（`finished` XOR `failed` XOR `cancelled`），终态后自动 `deleteLater`。
5. 公开信号只在 Client 所属线程发射；跨线程只传值。
6. 工具默认全关；围栏为空时文件/Shell 不可用；未见 handler 的确认请求按拒绝处理。
7. 异常不穿透公共 API；错误只经 `axon::Error` 表达。
8. 不新增第三方依赖。

## 10. 文档索引

| 想知道 | 看 |
| --- | --- |
| 全貌、签名级 API、阶段 2 开工依据 | [docs/design_zh.md](docs/design_zh.md) |
| 跨分册唯一口径（评审裁决 R-1～R-14） | [docs/design_zh.md §12.4](docs/design_zh.md) |
| 分层与集成、公共头规则、验收 | [docs/design/01-architecture_zh.md](docs/design/01-architecture_zh.md) |
| OpenAI/DeepSeek 字段、SSE、tool_calls、错误映射 | [docs/design/02-protocol_zh.md](docs/design/02-protocol_zh.md) |
| 工具清单、开关、安全策略、配置字段全集 | [docs/design/03-tools-config_zh.md](docs/design/03-tools-config_zh.md) |
| 信号清单、线程、流式合并、生命周期 | [docs/design/04-qt-async_zh.md](docs/design/04-qt-async_zh.md) |
| 项目简介与路线图 | [README.md](README.md)、[docs/Axon_zh.md](docs/Axon_zh.md) |

## 11. 阶段路线图

| 阶段 | 内容 | 状态 |
| --- | --- | --- |
| 1 | 设计文档（主文档 + 四份分册） | 完成，已评审 |
| 2 | 接口骨架（13 公开头 + pimpl 桩 + CMake + 守卫） | 完成，已评审（未编译验证） |
| 3 | Tests（QtTest、假件、三层兜底） | 完成，已评审（未编译验证） |
| 4 | 实现（协议、工具、线程、核心域） | 未开始 |
| 5 | Example（Chat/Tool/ToSoftware/Harness） | 未开始 |
