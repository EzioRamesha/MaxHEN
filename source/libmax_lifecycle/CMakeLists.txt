add_library(max_lifecycle STATIC
  source/app_lifecycle.cpp
  source/kqueue_reactor.cpp
)
max_configure_library(max_lifecycle CXX_STANDARD 20 NO_EXCEPTIONS)
target_include_directories(max_lifecycle PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
