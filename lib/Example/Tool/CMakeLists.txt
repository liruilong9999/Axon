# Tool 示例：工具注册、启用/禁用与工具调用
#
# 阶段 5 已实现：main.cpp 为工具场景（自定义 echo_tool、内置 os_info、启用与工具调用事件）。
add_executable(axon_example_tool main.cpp)
target_link_libraries(axon_example_tool PRIVATE axon_example_common Axon::Axon)
target_compile_features(axon_example_tool PRIVATE cxx_std_11)
set_target_properties(axon_example_tool PROPERTIES AUTOMOC ON)
if(MSVC)
    target_compile_options(axon_example_tool PRIVATE /utf-8)
endif()
