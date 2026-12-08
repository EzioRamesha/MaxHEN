add_library(max_plugin_bridge STATIC source/plugin_ui_bridge.cpp)
max_configure_library(max_plugin_bridge CXX_STANDARD 20)
target_include_directories(max_plugin_bridge PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_plugin_bridge PUBLIC max_plugin_ui)
