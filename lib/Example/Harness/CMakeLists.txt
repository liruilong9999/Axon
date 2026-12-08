# Harness 示例：联调宿主（默认离线，内置 OfflineProvider）
#
# 阶段 5 已实现：默认离线自检（公开端口实现的假 provider + 本地工具），加 --live 才走真实网络。
#
# 离线模式：示例源码只用 QtCore + 公开头，不 include QtNetwork；库对 QtNetwork 的依赖是
# PRIVATE（静态库以 $<LINK_ONLY:...> 传播给最终可执行文件），因此本目标无需手动
# find_package/target_link_libraries Qt5::Network，也不需要联网即可运行。
add_executable(axon_example_harness main.cpp)
target_link_libraries(axon_example_harness PRIVATE axon_example_common Axon::Axon)
target_compile_features(axon_example_harness PRIVATE cxx_std_11)
set_target_properties(axon_example_harness PROPERTIES AUTOMOC ON)
if(MSVC)
    target_compile_options(axon_example_harness PRIVATE /utf-8)
endif()
