# Axon 测试（lib/Tests）

基于 QtTest 的单元 / 契约测试。设计依据：主文档 §10（测试策略）、02 §8.3（P-01～P-20）、
03 §8.3（T-01～T-36，含阶段 3 增补的 T-33～T-36）、04 §8.3（A-01～A-17）。

> **未编译验证**：仓库当前**无 C++ 编译器与 Qt 套件**，本目录的所有用例尚未编译、未运行。
> 构建/测试通过必须标注"未编译验证"，不得声称通过（AGENTS.md §3.1）。
>
> **阶段顺序说明**：阶段 3 只落测试代码与假件；`Config::deepSeekDefaults/fromJson/validate/toJson`、
> `Error::isError/toString` 等库内实现属于阶段 4，因此**当前即使有编译器，链接阶段也会因缺少符号而失败**，
> 这是阶段划分的预期状态（不是测试缺陷）。实现到位后再一次性编译、运行并按 §10 的门禁判定。

## 1. 分层

| 层 | 覆盖内容 | 依赖 | 判定 |
| --- | --- | --- | --- |
| 单元 | 配置解析/校验（`tst_config`）、错误模型（`tst_error`）、SSE 分帧、JSON 编解码、路径围栏、危险命令规则 | 无网络、无进程、无文件 | 纯函数断言（`QVERIFY`/`QCOMPARE`） |
| 契约 | 协议事件序列（`FakeHttpTransport` 可控分片）、工具执行（`FakeTool`/临时目录）、请求状态机（`FakeLlmProvider`） | 仓库内假件（`fake/`） | QtTest + `QSignalSpy` + `QTRY_*` |
| 端到端 | Harness 示例离线跑通"流式 + 工具调用" | 假件 | 手工，不进门禁 |

硬约束：

1. **完全不联网**：测试只与仓库内假件交互；真实网络只在阶段 5 的 Example 里手工验证。
2. **禁止 `sleep`**：异步等待一律用 `QTRY_VERIFY` / `QTRY_COMPARE`（默认超时 5 s，可局部调小）。
3. **毫秒级、可重复**：不依赖机器速度、不依赖真实时间/时区/网络；平台专有项用 `QSKIP("原因")`。
4. **白盒测试可以 include `src/` 内部头（仅测试使用）**：阶段 3 的契约测试需要在实现落地前锁定
   内部接缝（`PathGuard`、`FileReadTool`、`ShellExecTool`、`ToolPolicyImpl`、`ToolExecutor`、
   `OsInfoTool` 等），因此测试用相对路径 include `../Axon/src/...`。
   这些头**不得**出现在 `lib/Axon/include/` 之外的公开 API 里，也不得被阶段 5 的 Example 引用；
   反之，`fake/` 实现的是**公开端口**（`LlmProvider`、`ToolApprovalHandler`、`Tool`），
   不需要私有头。白盒 include 只是"测试先行契约"的表达方式，评审时可逐条核对。

## 2. 目录与命名

```txt
lib/Tests/
├─ CMakeLists.txt            每个 tst_*.cpp 一个可执行目标 + add_test
├─ tst_config.cpp            配置：deepSeekDefaults / fromJson / validate / toJson
├─ tst_error.cpp             错误模型：ErrorCode 清单、toString 格式与脱敏、元类型
├─ tst_sse.cpp               SSE 分帧与协议事件序列（P-01～P-20）
├─ tst_request_state.cpp     Request 状态机与生命周期（A-01～A-05、A-07～A-11、A-14）
├─ tst_async.cpp             异步事件、线程与队列投递（A-01/A-06/A-10/A-12/A-13/A-14/A-17）
├─ tst_approval.cpp          确认应答所有权 A-16 + Client 级工具链路（T-01～T-06/T-24/T-25/T-27/T-30/T-33）
├─ tst_tools_file.cpp        文件工具与围栏（T-07～T-16、T-26）
├─ tst_tools_shell.cpp       Shell 工具、危险命令与执行器（T-17、T-21～T-23）
├─ tst_tool_policy.cpp       策略判定表驱动（T-17、白名单、确认开关）
├─ fake/                     假件（FakeLlmProvider / FakeHttpTransport / FakeTool / FakeApprovalHandler）
├─ consumers/                A9 消费者样例（不参与主构建，见第 4 节）
│  ├─ addsub/                add_subdirectory 集成
│  └─ findpkg/               find_package(Axon 0.1) 安装导出集成
└─ README.md                 本文件
```

命名约定：

- 文件：`tst_<被测模块>.cpp`（小写+下划线），被测模块与 `lib/Axon` 的目录/头文件对应。
- 测试类：`Test<模块>`（大驼峰），`Q_OBJECT`；`QTEST_GUILESS_MAIN`（无线程/界面需求时）。
- 用例方法：`<模块>_<场景>_<期望>`，例如 `fromJson_rangeError_returnsConfigInvalidRange`。
- 断言风格：常量在左（`QVERIFY(false == error.isError())`），`if`/`for` 必须大括号（cpp-qt-style）。

## 3. 运行方式（阶段 3 起，未编译验证）

```powershell
# 一次配置（QT_DIR 指向 Qt5 的 CMake 包目录）
$env:QT_DIR = "C:\Qt\Qt5.14.2\5.14.2\msvc2017_64\lib\cmake\Qt5"
cmake -G "Visual Studio 18 2026" -A x64 -S lib -B lib/build
cmake --build lib/build --config Debug -- /m

# 只跑测试（CTest 用例名 = 目标名，例如 tst_config）
# 注意：`ctest --test-dir` 需要 CMake 3.20+，而本项目最低 3.16（AGENTS.md §3.1）→ 先 cd 再跑
cd lib/build
ctest -C Debug --output-on-failure
ctest -C Debug -R tst_config --output-on-failure
```

- 公开头守卫随构建跑：目标 `AxonGuards`（脚本 `lib/Axon/cmake/CheckPublicHeaders.cmake`），
  同时注册为 CTest 用例 `axon_public_headers`。
- 每个测试目标超时 60 s（`TIMEOUT` 属性），防止将来误引入阻塞调用把 CI 挂死。

## 4. A9 消费者样例

两个样例**不参与** Axon 主构建，各自是独立的最小工程（验证安装/嵌入两种集成路径）：

```powershell
# add_subdirectory：直接以子目录接入 lib/（会关闭 Axon 的 Tests/Example/守卫）
cmake -G "Visual Studio 18 2026" -A x64 -S lib/Tests/consumers/addsub -B lib/build/addsub
cmake --build lib/build/addsub --config Debug

# find_package(Axon 0.1)：先安装到独立前缀，再让消费者按版本查找
cmake -G "Visual Studio 18 2026" -A x64 -S lib -B lib/build/axon -DCMAKE_INSTALL_PREFIX=lib/build/prefix
cmake --build lib/build/axon --config Debug --target INSTALL
cmake -G "Visual Studio 18 2026" -A x64 -S lib/Tests/consumers/findpkg -B lib/build/findpkg `
      -DCMAKE_PREFIX_PATH=lib/build/prefix
cmake --build lib/build/findpkg --config Debug
```

验收口径（主文档 §11.2 A9/A10）：两条路径"**配置阶段**通过"；A10 还要求消费者不手动追加
`Qt5::Network` 也能链接（静态库 `$<LINK_ONLY:Qt5::Network>` + `AxonConfig.cmake` 的
`find_dependency(Qt5 … COMPONENTS Core Network)`）。**当前无编译环境，以上均未验证。**

## 5. 用例索引（阶段 3 逐批补充）

| 文件 | 用例数 | 对应设计用例 |
| --- | --- | --- |
| `tst_config.cpp` | 见文件头覆盖表 | §10.2 单元层"配置解析/校验"；03 §6.2/§6.4/§6.5 默认值、校验、密钥 |
| `tst_error.cpp` | 见文件头覆盖表 | §10.2 单元层"错误映射"；01 §3.4、02 §7.1、03 §3.3；A5/A-10 的前置断言 |
| `tst_sse.cpp` | 见文件头覆盖表 | 02 §8.3 P-01～P-20（SSE 分帧、坏帧容忍、1 MiB 上限） |
| `tst_request_state.cpp` | 见文件头覆盖表 | 04 §8.3 A-01～A-05、A-07～A-11、A-14、N-09 |
| `tst_async.cpp` | 见文件头覆盖表 | 04 §8.3 A-01/A-06/A-10/A-12/A-13/A-14/A-17 |
| `tst_approval.cpp` | 19 | 04 §8.3 **A-16 七项**；03 §8.3 T-01～T-06、T-24、T-25、T-27、T-30、T-33（os_info） |
| `tst_tools_file.cpp` | 14 | 03 §8.3 T-07～T-16、T-26、T-35；空围栏 → `ToolPathInvalid` |
| `tst_tools_shell.cpp` | 11（含 1 张 36 行数据表） | 03 §8.3 T-17、T-21～T-23、T-34、T-36（空围栏）；执行器：Deny 拦截 / 错误码保留 / 异常兜底 |
| `tst_tool_policy.cpp` | 6（3 张数据表，15 行） | 03 §5.5.1 档位、§4.2 白名单、§5.5.1 确认开关、§5.6 fail-closed |

延后与缺口（有文件内依据，非静默遗漏）：

- **T-26 日志脱敏**：阶段 3 只锁"工具层日志不得出现文件内容/密钥/围栏绝对路径"（`tst_tools_file.cpp`）；
  "开 debug 跑 T-07/T-23"的 Client 级回归依赖库内 `AxonLog`（阶段 4），留阶段 5 Harness 离线验证。
- **T-31 工具循环上限**：由 `tst_request_state.cpp` 的 `t31_maxToolRoundsExceeded` 覆盖
  （`FakeLlmProvider::setTurnEvents` 逐轮投递 `tool_calls`）。
- **T-32 跨线程误用**：由 `tst_async.cpp` 的 `a14_crossThreadCall_rejectedInRelease` 覆盖。
- **T-29 工具串行**：由 `tst_async.cpp` 的 `a13_serialLimit_twoToolsDoNotOverlap` 覆盖。
- 确认超时用例一律用 `confirmationTimeoutMs` 的**合法下限 1000 ms**（`ToolPolicy.h:42`），
  不再使用低于下限的 100 ms；因此单条用例耗时约 1 s，仍在 CTest 60 s 兜底内。
