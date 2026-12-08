add_library(max_rtld STATIC source/rtld_inspector.cpp)
max_configure_library(max_rtld C_STANDARD 11 CXX_STANDARD 20)
target_include_directories(max_rtld PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_rtld PUBLIC max_platform)
