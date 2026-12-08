# A9 消费者样例：find_package(Axon) 安装导出集成
#
# 用途：验证安装导出骨架（AxonConfig.cmake / AxonConfigVersion.cmake / AxonTargets.cmake）
# 这条路径（主文档 §9.1/§9.2、01 分册 §4.5）。
#
# 用法（未编译验证：仓库当前无 C++ 编译器与 Qt 套件）：
#   1) 先安装 Axon 到独立前缀：
#      cmake -G "Visual Studio 18 2026" -A x64 -S lib -B build/axon -DCMAKE_INSTALL_PREFIX=build/prefix
#      cmake --build build/axon --config Debug --target INSTALL
#   2) 消费者以版本约束查找（验证 AxonConfigVersion.cmake）：
#      cmake -G "Visual Studio 18 2026" -A x64 -S lib/Tests/consumers/findpkg -B build/findpkg \
#            -DCMAKE_PREFIX_PATH=build/prefix
#      cmake --build build/findpkg --config Debug
#
# 该样例**不参与** Axon 主构建（lib/CMakeLists.txt 不会 add_subdirectory 它）。
cmake_minimum_required(VERSION 3.16)

project(AxonConsumerFindPkg LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Qt5 5.12 REQUIRED COMPONENTS Core)

# 版本约束走 AxonConfigVersion.cmake（SameMajorVersion，主版本 0 内兼容）
find_package(Axon 0.1 CONFIG REQUIRED)

add_executable(axon_consumer_findpkg main.cpp)
target_link_libraries(axon_consumer_findpkg PRIVATE Axon::Axon)

if(MSVC)
    target_compile_options(axon_consumer_findpkg PRIVATE /utf-8)
endif()
