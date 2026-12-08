add_library(max_plugin_ui STATIC source/plugin_ui.cpp)
max_configure_library(max_plugin_ui CXX_STANDARD 20 NO_EXCEPTIONS)
target_include_directories(max_plugin_ui PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
