# MaxHEN shared ptrace + ELF inject primitives (single authid policy).

set(_elfldr_sources source/pt.c)
if(MAXHEN_PLATFORM STREQUAL "PS5")
  list(APPEND _elfldr_sources source/elfldr.c)
endif()

add_library(max_elfldr STATIC ${_elfldr_sources})
max_configure_library(max_elfldr C_STANDARD 17 PROFILE nostdlib_c)
# Authid policy: no per-syscall flip in pt.c; injectors elevate once at entry.
target_compile_definitions(max_elfldr PRIVATE MAX_ELFLDR_NO_PER_CALL_AUTHID=1)
target_include_directories(max_elfldr
  PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${MAXHEN_SOURCE_DIR}/libmax_platform/include"
)
