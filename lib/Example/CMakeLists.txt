# Axon 示例（阶段 5：Chat / Tool / ToSoftware / Harness）
#
# 设计依据：docs/design_zh.md §6.4/§9.3、01 分册 §2.5/§6、AGENTS.md §3。
#
# 约束：
# - 每个场景一个可执行目标（axon_example_chat / axon_example_tool /
#   axon_example_software / axon_example_harness），统一链接 Axon::Axon 与公共装配库。
# - 只用 QtCore：Axon 的 PUBLIC 依赖已带 Qt5::Core；QtNetwork 是 Axon 的 PRIVATE 依赖，
#   静态库经 $<LINK_ONLY:...> 传播给最终可执行文件，示例源码不出现任何网络类型。
# - 密钥只从运行时环境变量读取（common/ExampleConfig.cpp），不写进 JSON、不落盘。
# - 本目录**未编译验证**：仓库当前无 C++ 编译器与 Qt 套件（AGENTS.md §3.1）。

# 公共装配库：读 config.json + 环境变量 → axon::Config（example 侧 I/O；库内不读）
add_library(axon_example_common STATIC
    common/ExampleConfig.cpp
    common/ExampleConfig.h)
target_link_libraries(axon_example_common PUBLIC Axon::Axon)
target_compile_features(axon_example_common PUBLIC cxx_std_11)
# 让场景目标可以直接 #include "ExampleConfig.h"
target_include_directories(axon_example_common
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/common")
set_target_properties(axon_example_common PROPERTIES AUTOMOC ON)
if(MSVC)
    target_compile_options(axon_example_common PRIVATE /utf-8)
endif()

add_subdirectory(Chat)
add_subdirectory(Tool)
add_subdirectory(ToSoftware)
add_subdirectory(Harness)
