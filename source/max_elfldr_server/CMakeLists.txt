add_executable(max_elfldr_server source/main.c)
max_configure_executable(max_elfldr_server
  C_STANDARD 17
  OUTPUT_NAME "max_elfldr.elf"
  NO_GC_SECTIONS
  NO_CXX_PEDANTIC
  RELEASE_O3
)
target_compile_definitions(max_elfldr_server PRIVATE
  _POSIX_SOURCE
  _POSIX_C_SOURCE=200112
  __BSD_VISIBLE=1
  __XSI_VISIBLE=500
)
target_compile_options(max_elfldr_server PRIVATE
  $<$<NOT:$<CONFIG:Release>>:-O2>
)
target_link_libraries(max_elfldr_server PRIVATE max_platform max_elfldr)
