# PS5SDK - pipe pirate / kernel r/w primitive + injector

add_library(NineS STATIC
  src/injector.c
  src/main.c
  src/notify.c
)
max_configure_library(NineS C_STANDARD 17 PROFILE nostdlib_c)
target_compile_options(NineS PRIVATE -Werror)
target_include_directories(NineS
  PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${MAXHEN_SOURCE_DIR}/libmax_platform/include"
)
target_link_libraries(NineS PUBLIC max_elfldr max_proc)
