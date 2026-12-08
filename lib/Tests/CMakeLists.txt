# Axon 测试（阶段 3）：QtTest 单元 / 契约测试
#
# 设计依据：主文档 §10、02 分册 §8.3、03 分册 §8.3、04 分册 §8.3、AGENTS.md §3。
#
# 测试约束（硬性）：
# - 完全不联网：只用仓库内假件（`fake/`），不发起真实请求、不读真实配置。
# - 禁止 sleep：异步断言一律用 `QTRY_*`，单个用例毫秒级。
# - 每个 `tst_*.cpp` 一个 QtTest 可执行目标，CTest 用例名与目标名一致。
# - 未编译验证：仓库当前无 C++ 编译器与 Qt 套件，本目录的构建与用例均未实际运行。

find_package(Qt5 5.12 REQUIRED COMPONENTS Test)

# ----------------------------------------------------------------------------
# 假件库：FakeLlmProvider / FakeHttpTransport / FakeTool / FakeApprovalHandler
# 只收录当前已存在的 .cpp；假件需要实现内部端口，允许 include src/ 私有头。
#
# 阶段 3 评审 M-01 新增：fake/FakeApprovalHandler.cpp（确认链路 A-16 的假件），
# 与其它假件一样由下面的 GLOB 自动纳入，无需单独登记。
# ----------------------------------------------------------------------------
file(GLOB AXON_TEST_FAKE_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/fake/*.cpp")
if(AXON_TEST_FAKE_SOURCES)
    add_library(axon_test_fakes STATIC ${AXON_TEST_FAKE_SOURCES})
    target_link_libraries(axon_test_fakes PUBLIC Axon::Axon Qt5::Test)
    target_include_directories(axon_test_fakes
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/fake"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../Axon/src")
    if(MSVC)
        target_compile_options(axon_test_fakes PRIVATE /utf-8)
    endif()
else()
    message(STATUS "[Axon.Tests] 尚未发现 fake/*.cpp，假件库暂不创建（并行产出后自动纳入）")
endif()

# ----------------------------------------------------------------------------
# 每个 tst_*.cpp 一个可执行目标；链接 Axon（公开 API）与 Qt5::Test，
# 以及（若已存在）假件库。注意：Axon 静态库会把 Qt5::Network 以
# $<LINK_ONLY:...> 传播进来，但测试代码不得使用任何网络类型、不发起真实请求。
#
# 阶段 3 评审 M-01 新增：tst_approval.cpp（确认应答所有权 A-16 + Client 级工具链路补测），
# 由下面的 tst_*.cpp GLOB 自动生成同名可执行目标与 CTest 用例（AUTOMOC、/utf-8、TIMEOUT 60）。
# ----------------------------------------------------------------------------
file(GLOB AXON_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tst_*.cpp")
list(SORT AXON_TEST_SOURCES)
if(NOT AXON_TEST_SOURCES)
    message(STATUS "[Axon.Tests] 尚未发现 tst_*.cpp（阶段 3 并行产出中）")
endif()

foreach(_test_source IN LISTS AXON_TEST_SOURCES)
    get_filename_component(_test_name "${_test_source}" NAME_WE)

    add_executable(${_test_name} ${_test_source})
    target_link_libraries(${_test_name} PRIVATE Axon::Axon Qt5::Test)
    if(TARGET axon_test_fakes)
        target_link_libraries(${_test_name} PRIVATE axon_test_fakes)
    endif()

    # 测试类带 Q_OBJECT（QTEST_*_MAIN 生成 main），需要 moc
    set_target_properties(${_test_name} PROPERTIES AUTOMOC ON)
    if(MSVC)
        target_compile_options(${_test_name} PRIVATE /utf-8)
    endif()

    add_test(NAME ${_test_name} COMMAND ${_test_name})
    # 单个用例毫秒级；60 s 兜底，防止将来误引入阻塞调用把 CI 挂死
    set_tests_properties(${_test_name} PROPERTIES TIMEOUT 60)
endforeach()
