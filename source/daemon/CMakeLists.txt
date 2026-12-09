file(GLOB _daemon_sources CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

set(_miniz_c "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/cheat_support/miniz.c")
set_source_files_properties("${_miniz_c}" PROPERTIES COMPILE_FLAGS "-w")

add_executable(daemon ${_daemon_sources} "${_miniz_c}")
max_configure_executable(daemon C_STANDARD 11 CXX_STANDARD 20)
target_include_directories(daemon PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/cheat_support"
)
add_dependencies(daemon max_version)
# Supervises private :9020 via external :9021 (raw ELF bytes), then restarts
# staged /data/MaxHEN/bin/util.elf via private :9020 file: URI.
target_link_libraries(daemon PRIVATE
  max_ipc
  max_settings
  max_proc
  max_rtld
  max_fps
  max_x64_reloc
  max_platform
  max_ready
  max_lifecycle
  max_patch
  max_plugin_session
  max_plugin_bridge
  max_plugin_manager
  max_elfldr
  max_sprx
  max_elfldr_remote
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:NineS>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceSystemService>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceNotification>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceUserService>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceAudioOut>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceNetCtl>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceSysCore>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:kernel_sys>
)
