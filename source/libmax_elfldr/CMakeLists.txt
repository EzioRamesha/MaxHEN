# MaxHEN shared ptrace + ELF inject primitives (single authid policy).

add_library(max_elfldr STATIC
  source/pt.c
  source/elfldr.c
)
max_configure_library(max_elfldr C_STANDARD 17 PROFILE nostdlib_c)
# Authid policy: no per-syscall flip in pt.c; injectors elevate once at entry.
target_compile_definitions(max_elfldr PRIVATE MAX_ELFLDR_NO_PER_CALL_AUTHID=1)
target_include_directories(max_elfldr
  PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${MAXHEN_SOURCE_DIR}/libmax_platform/include"
)
