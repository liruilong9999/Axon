# ToSoftware 示例：存量 C++/Qt 软件的最小接入（注入配置 + 连信号）
#
# 阶段 5 已实现：main.cpp 为存量软件接入场景（注入配置 + 4 条 connect，事件循环归宿主）。
add_executable(axon_example_software main.cpp)
target_link_libraries(axon_example_software PRIVATE axon_example_common Axon::Axon)
target_compile_features(axon_example_software PRIVATE cxx_std_11)
set_target_properties(axon_example_software PROPERTIES AUTOMOC ON)
if(MSVC)
    target_compile_options(axon_example_software PRIVATE /utf-8)
endif()
