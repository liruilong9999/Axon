# Axon 构建入口（阶段 2：接口骨架；功能实现在阶段 4）
#
# 用法（见 AGENTS.md §3.2；当前仓库无编译环境，全部结论标注"未编译验证"）：
#   cmake -G "Visual Studio 18 2026" -A x64 -S lib -B lib/build
#   cmake --build lib/build --config Debug -- /m
#
# 设计依据：docs/design_zh.md §9.2、01 分册 §6、AGENTS.md §3。
cmake_minimum_required(VERSION 3.16)

project(Axon VERSION 0.1.0 LANGUAGES CXX)

# 顶层判断：作为子目录接入时默认不构建 Tests/Example/守卫（低侵入）。
# 用 CMAKE_SOURCE_DIR 比较，不用 3.21 的 PROJECT_IS_TOP_LEVEL（R-13）。
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(AXON_IS_TOP_LEVEL ON)
else()
    set(AXON_IS_TOP_LEVEL OFF)
endif()

option(AXON_BUILD_TESTS "构建 Axon 测试（阶段 3）" ${AXON_IS_TOP_LEVEL})
option(AXON_BUILD_EXAMPLES "构建 Axon 示例（阶段 5）" ${AXON_IS_TOP_LEVEL})
option(AXON_BUILD_GUARDS "构建公开头/分层守卫（阶段 2）" ${AXON_IS_TOP_LEVEL})
option(AXON_SHARED "构建动态库（默认静态库；也可用 BUILD_SHARED_LIBS 切换）" OFF)

# Qt5 最低 5.12：公开头只用 Core；Network 是库内部依赖（PRIVATE，不进公开头）。
find_package(Qt5 5.12 REQUIRED COMPONENTS Core Network)

# CTest 根在 lib/ 一级开启（Axon 子目录里会挂公开头守卫用例）。
if(AXON_BUILD_TESTS)
    enable_testing()
endif()

add_subdirectory(Axon)

if(AXON_BUILD_TESTS)
    add_subdirectory(Tests)
endif()

if(AXON_BUILD_EXAMPLES)
    add_subdirectory(Example)
endif()
