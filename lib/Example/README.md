# Axon Example

Axon 的使用示例（阶段 5 已实现），四个场景各对应一个可执行目标：

| 目录 / 可执行目标 | 场景 |
| --- | --- |
| `Chat/` → `axon_example_chat` | 流式对话：`Client::create` → `createSession` → `send()`，`send()` 之后才 connect |
| `Tool/` → `axon_example_tool` | 工具：自定义 `echo_tool`、内置 `os_info`、`setToolEnabled` 与工具调用事件、宿主确认链路 |
| `ToSoftware/` → `axon_example_software` | 存量 C++/Qt 软件最小接入：注入配置 + 4 条 `connect`，事件循环仍是宿主的 |
| `Harness/` → `axon_example_harness` | 联调宿主：默认离线自检（内置 `OfflineProvider`），`--live` 才走真实网络 |

> **未编译验证**：仓库当前无 C++ 编译器与 Qt 套件（AGENTS.md §3.1），本目录的构建与运行结论
> 均未经真机验证。

## 构建

```powershell
$env:QT_DIR = "C:\Qt\Qt5.14.2\5.14.2\msvc2017_64\lib\cmake\Qt5"
cmake -G "Visual Studio 18 2026" -A x64 -S lib -B lib/build -DAXON_BUILD_EXAMPLES=ON
cmake --build lib/build --config Debug -- /m
```

- 目标名：`axon_example_chat`、`axon_example_tool`、`axon_example_software`、`axon_example_harness`。
- `AXON_BUILD_EXAMPLES` 默认在 `lib/` 作为顶层工程时开启；以子目录接入宿主工程时默认关闭。
- 示例源码只用 QtCore：QtNetwork 是库的 **PRIVATE** 依赖（静态库经 `$<LINK_ONLY:...>` 传播给
  最终可执行文件），示例无需自己 `find_package`/链接 QtNetwork。

## 入口参数与退出码

参数与退出码以各场景 `main.cpp` 为准（口径逐项核对过）：

| 目标 | 入口参数 | 退出码 |
| --- | --- | --- |
| `axon_example_chat` | `[config.json] [prompt]`：缺省 `config.example.json` 与内置提问 | `0` 成功；`1` 配置/Client/Session/`send()` 失败；`2` 请求失败（`failed`）；`3` 取消（`cancelled`）；`4` 事件循环提前退出且未收到任何终态 |
| `axon_example_tool` | `[config.json] [prompt]`：同上 | 同上（`1` 还包含工具注册/启用失败） |
| `axon_example_software` | `[config.json]`：提问固定在 `main.cpp`，没有第二个参数 | `0` 成功或"配置缺密钥空跑"；`1` 配置/Client/Session/`send()` 失败或请求失败；`3` 取消 |
| `axon_example_harness` | `[--live] [config.json]`：`--live` 才联网；非 `--` 参数中**最后一个**作为配置路径 | `0` 离线自检通过 / 在线成功 / 无密钥跳过 / 未给配置路径；`1` 配置或 Client 创建失败、`failed`、`cancelled`、超时 |

补充说明：

- `Chat`/`Tool` 不特判空密钥：库在发起网络请求前本地拦下并给 `ConfigMissingApiKey`，事件走
  `failed`，因此退出码是 `2`；`ToSoftware` 与 `Harness --live` 在示例侧先检查空密钥。
- `Chat`/`Tool` 只在"事件循环非 0 退出且未收到终态"时用 `4` 表示无终态异常退出。
- `Harness` 的离线自检不读配置：不带 `--live` 时即便传了路径参数也不会使用。

## 运行

先复制一份配置并按需改围栏/开关（**不要把真实密钥写进任何文件**）：

```powershell
Copy-Item lib\Example\config.example.json config.json
$env:DEEPSEEK_API_KEY = "sk-..."   # 只放环境变量；不要提交、不要写进 config.json

# 可执行文件路径随生成器/配置变化（MSVC 多配置生成器在 <config> 子目录）
.\lib\build\Example\Chat\Debug\axon_example_chat.exe .\config.json "用一句话介绍 Axon"
.\lib\build\Example\Tool\Debug\axon_example_tool.exe .\config.json
.\lib\build\Example\ToSoftware\Debug\axon_example_software.exe .\config.json
.\lib\build\Example\Harness\Debug\axon_example_harness.exe                       # 离线自检
.\lib\build\Example\Harness\Debug\axon_example_harness.exe --live .\config.json  # 真实网络
```

示例侧统一用 `loadExampleConfig(path, &config, &errorMessage)` 读文件并 `validate`，再调用
`applyEnvironmentOverrides(&config)` 从环境变量注入密钥（见 `common/ExampleConfig.*`）。

`Tool` 示例在代码里显式打开 `os_info`（并注册/启用 `echo_tool`），无需改 JSON；想试文件/Shell
工具时，在配置里把对应 `enabled` 置 `true` 并填 `tools.workspaceRoot`（围栏为空时文件与 Shell
不可用）。

## 环境变量

| 变量 | 用途 |
| --- | --- |
| `DEEPSEEK_API_KEY` | 密钥来源，变量名由 `provider.apiKeyEnv` 指定；example 读它并 `setApiKey()`，**库不读环境变量**。未设置且示例未特判时，首次请求由库本地报 `ConfigMissingApiKey`（不发起网络请求，`Chat`/`Tool` 退出码 `2`）。 |

## Harness：默认离线自检

`axon_example_harness` 不带参数即**离线自检**，用于无网络的联调与回归：

- 不联网、无需密钥；只用公开端口实现：`axon::LlmProvider` 的 `OfflineProvider`（按轮投递事件，
  一律 `QMetaObject::invokeMethod(context=sink, Qt::QueuedConnection)`，与真实适配器同线程语义，
  sink 先析构时未投递事件由 Qt 丢弃）与 `axon::Tool` 的 `local_echo`，经
  `Client::createWithProvider` 注入；
- 跑通"配置 → 请求 → 流式正文 → 工具调用一次 → 最终文本"闭环，并自查：`sendChat` 恰好 2 次、
  工具恰好执行 1 次、工具事件各 1 次、终态恰好 1 个 `finished`（无 `failed`/`cancelled`）、
  `toolRounds == 1`、正文与工具结果非空；
- 退出码：`0` 全部自查通过；`1` 任一自查失败或 5000 ms 超时兜底。

加 `--live <config.json>` 才走真实网络：需要环境变量 `DEEPSEEK_API_KEY`，没有密钥时只打印中文
提示并退出 `0`（不算失败）；配置错误、Client 创建失败、请求失败或 120000 ms 超时退出 `1`。

## 密钥与配置边界

- 库内**不读文件、不读环境变量、无全局配置**；文件与环境变量只在 example 侧处理
  （`common/ExampleConfig.*`）。
- `config.example.json` 的 `"apiKey": ""` 是样例留空值：库的 `Config::fromJson` 不读密钥，
  发现该键会忽略并给出告警；密钥只能经 `provider.apiKeyEnv`（环境变量）或运行期
  `Client::setApiKey()` 注入。
- 日志与错误消息不打印密钥；示例只打印"来源变量名"。
