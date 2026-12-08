# A9 消费者样例：add_subdirectory 集成
#
# 用途：验证"把 Axon 作为子目录接入存量工程"这条路径（主文档 §9.1/§9.3、01 分册 §4.2）。
# 用法（未编译验证：仓库当前无 C++ 编译器与 Qt 套件）：
#   $env:QT_DIR = "C:\Qt\Qt5.14.2\5.14.2\msvc2017_64\lib\cmake\Qt5"
#   cmake -G "Visual Studio 18 2026" -A x64 -S lib/Tests/consumers/addsub -B build/addsub
#   cmake --build build/addsub --config Debug
#
# 该样例**不参与** Axon 主构建（lib/CMakeLists.txt 不会 add_subdirectory 它）。
cmake_minimum_required(VERSION 3.16)

project(AxonConsumerAddSub LANGUAGES CXX)

# 宿主工程自己的语言级别（Axon 只要求 C++11，不劫持宿主设置）
set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Qt5 5.12 REQUIRED COMPONENTS Core)

# 作为子目录接入时默认不构建 Axon 的 Tests/Example/守卫（低侵入）
set(AXON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(AXON_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(AXON_BUILD_GUARDS OFF CACHE BOOL "" FORCE)

# ../../../ = lib/（Axon 构建入口）；采用 main 文档 §9.1 的写法
add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../../.." axon-build)

add_executable(axon_consumer_addsub main.cpp)
target_link_libraries(axon_consumer_addsub PRIVATE Axon::Axon)

if(MSVC)
    # 源码 UTF-8 无 BOM（Agents.md §8）
    target_compile_options(axon_consumer_addsub PRIVATE /utf-8)
endif()
