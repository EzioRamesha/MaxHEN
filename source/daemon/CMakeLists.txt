file(GLOB _daemon_sources CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)
if(NOT MAXHEN_PLATFORM STREQUAL "PS4")
  list(FILTER _daemon_sources EXCLUDE REGEX ".*/ps4_compat_stubs\\.cpp$")
endif()

set(_miniz_c "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/cheat_support/miniz.c")
set(_sha256_c "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/cheat_support/sha256.c")
set_source_files_properties("${_miniz_c}" "${_sha256_c}" PROPERTIES COMPILE_FLAGS "-w")

set(_ntfs_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/ntfs")
set(_ntfs_sources
  "${_ntfs_dir}/bdev.c"
  "${_ntfs_dir}/part.c"
  "${_ntfs_dir}/ntfs.c"
  "${_ntfs_dir}/ntfs_write.c"
  "${_ntfs_dir}/utf.c"
)
set_source_files_properties(${_ntfs_sources} PROPERTIES COMPILE_FLAGS "-w")

add_executable(daemon ${_daemon_sources} "${_miniz_c}" "${_sha256_c}" ${_ntfs_sources})
max_configure_executable(daemon C_STANDARD 11 CXX_STANDARD 20)
set(MAX_WEB_STUDIO_HTML "${CMAKE_CURRENT_SOURCE_DIR}/../../assets/web_studio/index.html")
target_compile_definitions(daemon PRIVATE
  MAX_WEB_STUDIO_HTML="${MAX_WEB_STUDIO_HTML}"
)
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/remote_pkg_http.cpp"
  PROPERTIES OBJECT_DEPENDS "${MAX_WEB_STUDIO_HTML}"
)
target_include_directories(daemon PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/cheat_support"
  "${_ntfs_dir}"
)
if(MAXHEN_PLATFORM STREQUAL "PS5")
  set(MAX_CURL_ROOT "${PS5_PAYLOAD_SDK}/target/user/homebrew")
  set(MAX_CURL_CA_BUNDLE "${MAX_CURL_ROOT}/etc/ca-bundle.crt")
  if(EXISTS "${MAX_CURL_ROOT}/include/curl/curl.h" AND
     EXISTS "${MAX_CURL_ROOT}/lib/libcurl.a" AND
     EXISTS "${MAX_CURL_CA_BUNDLE}")
    target_compile_definitions(daemon PRIVATE
      CURL_STATICLIB
      MAX_DAEMON_HAS_CURL=1
      MAX_CURL_CA_BUNDLE="${MAX_CURL_CA_BUNDLE}"
      MAXHEN_GDRIVE_CLIENT_ID="$ENV{MAXHEN_GDRIVE_CLIENT_ID}"
      MAXHEN_GDRIVE_CLIENT_SECRET="$ENV{MAXHEN_GDRIVE_CLIENT_SECRET}"
    )
    set_source_files_properties(
      "${CMAKE_CURRENT_SOURCE_DIR}/source/daemon_gdrive_curl.cpp"
      PROPERTIES OBJECT_DEPENDS "${MAX_CURL_CA_BUNDLE}"
    )
    target_include_directories(daemon SYSTEM PRIVATE "${MAX_CURL_ROOT}/include")
    target_link_directories(daemon PRIVATE
      "${MAX_CURL_ROOT}/lib"
      "${PS5_PAYLOAD_SDK}/target/lib"
    )
  endif()
endif()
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
  SceSystemService
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceNotification>
  SceUserService
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceAudioOut>
  SceNetCtl
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:SceSysCore>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:curl>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:psl>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:ssl>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:crypto>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:zstd>
  $<$<STREQUAL:${MAXHEN_PLATFORM},PS5>:z>
  kernel_sys
)
