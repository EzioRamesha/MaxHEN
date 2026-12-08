add_library(max_patch STATIC
  source/cheat_file_model.c
  source/cheat_applier.cpp
  source/patch_engine.cpp
  source/target_coordinator.cpp
)
max_configure_library(max_patch C_STANDARD 11 CXX_STANDARD 20)
target_include_directories(max_patch PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_patch PUBLIC max_platform)
