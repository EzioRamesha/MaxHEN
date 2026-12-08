add_library(max_proc STATIC
  source/proc.cpp
  source/ucred.cpp
  source/proc_query.cpp
  source/proc_dmap.cpp
)
max_configure_library(max_proc C_STANDARD 11 CXX_STANDARD 20 NO_EXCEPTIONS)
target_include_directories(max_proc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_proc PRIVATE max_platform)
