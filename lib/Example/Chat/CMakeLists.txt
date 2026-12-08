# Chat 示例：流式与非流式对话
#
# 阶段 5 已实现：main.cpp 为流式对话场景（配置装载 → Client → Session → Request → 信号）。
add_executable(axon_example_chat main.cpp)
target_link_libraries(axon_example_chat PRIVATE axon_example_common Axon::Axon)
target_compile_features(axon_example_chat PRIVATE cxx_std_11)
set_target_properties(axon_example_chat PROPERTIES AUTOMOC ON)
if(MSVC)
    target_compile_options(axon_example_chat PRIVATE /utf-8)
endif()
