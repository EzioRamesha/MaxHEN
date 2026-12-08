# MaxHEN shared Detour + hde64 (shellui injectees)

add_library(max_detour STATIC
  source/detour.cpp
  source/hotpatch.cpp
  source/trampoline_arena.cpp
)
max_configure_library(max_detour C_STANDARD 11 CXX_STANDARD 20 NO_EXCEPTIONS C_G0)
target_include_directories(max_detour PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
# Logging symbols (shellui_log) come from max_ipc at final link.
target_link_libraries(max_detour PUBLIC max_platform max_x64_reloc PRIVATE max_ipc)
