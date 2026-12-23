# 示例插件：演示 relayer 纯 C 插件 ABI（与宿主完全解耦，不链接 Qt）
add_library(example_plugin SHARED example_plugin.cpp)

target_include_directories(example_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../src/gui")

set_target_properties(example_plugin PROPERTIES
    PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/plugins"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/plugins"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
