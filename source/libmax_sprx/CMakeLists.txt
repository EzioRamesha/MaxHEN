add_library(max_sprx STATIC
  source/sprx_loader.cpp
  source/sprx_catalog.cpp
  source/sprx_plugin_manager.cpp
  source/ptrace_sprx_runtime.cpp
)
max_configure_library(max_sprx CXX_STANDARD 20 PROFILE sprx)
target_include_directories(max_sprx
  PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${MAXHEN_SOURCE_DIR}/libmax_platform/include"
)
target_link_libraries(max_sprx PUBLIC max_elfldr max_proc)
