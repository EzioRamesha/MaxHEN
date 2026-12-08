add_library(max_fps STATIC
  source/fps_formula.cpp
  source/fps_dce.cpp
  source/fps_agc.cpp
  source/fps_publish.cpp
  source/fps_bc.cpp
)
max_configure_library(max_fps C_STANDARD 11 CXX_STANDARD 20 NO_EXCEPTIONS)
target_include_directories(max_fps PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_fps PUBLIC max_proc max_rtld max_x64_reloc PRIVATE max_platform)
