# Axon 库目标（阶段 2：公开头 + 实现桩，无功能实现）
#
# 设计依据：docs/design_zh.md §9.2/§11.1、01 分册 §5.5/§6。
#
# 阶段 2 的源文件策略：实现桩由并行任务产出，因此实现文件**按目录扫描**，
# 只收录当前**已存在**的 .cpp（未实现的文件不列）；阶段 4 实现齐备后可在此
# 收成显式清单，便于逐文件评审。

file(GLOB_RECURSE AXON_IMPL_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
file(GLOB AXON_PUBLIC_HEADERS CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/include/Axon/*.h")

# 库类型：默认静态库；-DAXON_SHARED=ON 或 BUILD_SHARED_LIBS=ON 切动态库。
if(AXON_SHARED OR BUILD_SHARED_LIBS)
    set(_axon_library_type SHARED)
else()
    set(_axon_library_type STATIC)
endif()

# 兜底：若此时还没有任何实现桩，生成一个空翻译单元，让库目标可配置。
# 它位于构建目录、不进仓库；阶段 4 有真实实现后自然不再生成。
if(NOT AXON_IMPL_SOURCES)
    set(_axon_anchor "${CMAKE_CURRENT_BINARY_DIR}/AxonAnchor.cpp")
    if(NOT EXISTS "${_axon_anchor}")
        file(WRITE "${_axon_anchor}" "// 阶段 2 骨架：暂无实现桩时的空翻译单元\n")
    endif()
    list(APPEND AXON_IMPL_SOURCES "${_axon_anchor}")
endif()

add_library(Axon ${_axon_library_type} ${AXON_IMPL_SOURCES} ${AXON_PUBLIC_HEADERS})
add_library(Axon::Axon ALIAS Axon)

# C++11 由目标特性表达（不污染宿主工程的全局 CMAKE_CXX_STANDARD）
target_compile_features(Axon PUBLIC cxx_std_11)

# 公开头目录（安装后为 <prefix>/include）；src/ 只给库自身用，不进安装包
target_include_directories(Axon
    PUBLIC
        "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:include>"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src")

# 依赖：Core 公开；Network 私有（公开头不得出现网络类型，见 AGENTS.md §9 不变量 1）
target_link_libraries(Axon PUBLIC Qt5::Core PRIVATE Qt5::Network)

# 静态库的私有依赖需传播给使用方，否则使用方要手动链 Network（主文档 §9.2）
if(_axon_library_type STREQUAL "STATIC")
    target_link_libraries(Axon INTERFACE $<LINK_ONLY:Qt5::Network>)
endif()

# 源码 UTF-8 无 BOM，MSVC 必须 /utf-8（cpp-qt-style）；只作用于本目标
if(MSVC)
    target_compile_options(Axon PRIVATE /utf-8)
endif()

# moc：只有含 Q_OBJECT 的公开头（Client/Session/Request）与私有头需要；无 UI 资源
set_target_properties(Axon PROPERTIES
    AUTOMOC ON
    AUTOUIC OFF
    AUTORCC OFF)

# 导出宏：库内编译时定义 AXON_BUILDING_LIBRARY；动态库模式对使用方公开 AXON_SHARED
# （配合 Axon/Export.h，静态库默认展开为空）
target_compile_definitions(Axon PRIVATE AXON_BUILDING_LIBRARY)
if(_axon_library_type STREQUAL "SHARED")
    target_compile_definitions(Axon PUBLIC AXON_SHARED)
endif()

# ----------------------------------------------------------------------------
# 安装与导出骨架（find_package(Axon CONFIG)）：阶段 2 只保证结构就位，不承诺 ABI
# ----------------------------------------------------------------------------
include(GNUInstallDirs)

install(TARGETS Axon EXPORT AxonTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/Axon"
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT AxonTargets
    FILE AxonTargets.cmake
    NAMESPACE Axon::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Axon)

# 包的 *Config.cmake 骨架：find_dependency(Qt5 Core + Network) + include 目标导出文件。
# Network 必须一起 find_dependency：静态库 INTERFACE 带 `$<LINK_ONLY:Qt5::Network>`，
# 消费方只写 find_package(Axon) 而不自己找 Network 时，缺了它会在生成阶段报
# "target Qt5::Network not found"（动态库模式无副作用）。
# 不单独维护 .cmake.in 模板（只有几行，生成到构建目录即可）。
set(_axon_package_config "${CMAKE_CURRENT_BINARY_DIR}/AxonConfig.cmake")
file(WRITE "${_axon_package_config}"
"include(CMakeFindDependencyMacro)\n"
"find_dependency(Qt5 5.12 COMPONENTS Core Network)\n"
"include(\"\${CMAKE_CURRENT_LIST_DIR}/AxonTargets.cmake\")\n")
install(FILES "${_axon_package_config}"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Axon)

# 包版本文件：让 find_package(Axon 0.1) 能解析版本（同一主版本内兼容）。
# 版本由 lib/CMakeLists.txt 的 project(Axon VERSION ...) 提供，避免两处手写。
include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/AxonConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/AxonConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Axon)

# ----------------------------------------------------------------------------
# 守卫（阶段 2，随构建/CTest 运行；失败即阻断，见 01 分册 §5.5）
# ----------------------------------------------------------------------------
if(AXON_BUILD_GUARDS)
    # 1) 公开头自洽：每个公开头单独作为一个 TU 编译，只给 Qt5::Core
    set(_axon_hygiene_dir "${CMAKE_CURRENT_BINARY_DIR}/header_hygiene")
    file(MAKE_DIRECTORY "${_axon_hygiene_dir}")
    set(_axon_hygiene_sources "")
    foreach(_header IN LISTS AXON_PUBLIC_HEADERS)
        get_filename_component(_header_name "${_header}" NAME_WE)
        set(_hygiene_source "${_axon_hygiene_dir}/${_header_name}.cpp")
        file(WRITE "${_hygiene_source}"
            "// 公开头自洽守卫：单独编译 <Axon/${_header_name}.h>\n"
            "#include <Axon/${_header_name}.h>\n")
        list(APPEND _axon_hygiene_sources "${_hygiene_source}")
    endforeach()
    add_library(AxonHeaderHygiene OBJECT ${_axon_hygiene_sources})
    target_link_libraries(AxonHeaderHygiene PRIVATE Qt5::Core)
    target_include_directories(AxonHeaderHygiene PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
    if(MSVC)
        target_compile_options(AxonHeaderHygiene PRIVATE /utf-8)
    endif()

    # 2) 静态扫描：公开头仅 QtCore / 禁用符号 / 核心域零 I/O / 适配器不互引
    add_custom_target(AxonGuards
        COMMAND ${CMAKE_COMMAND}
                -DAXON_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckPublicHeaders.cmake
        COMMENT "扫描 Axon 公开头与分层依赖（仅 QtCore / 禁用符号 / 核心域零 I/O）"
        VERBATIM)

    if(AXON_BUILD_TESTS)
        add_test(NAME axon_public_headers
            COMMAND ${CMAKE_COMMAND}
                    -DAXON_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckPublicHeaders.cmake)
    endif()
endif()
