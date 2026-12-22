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

set(_7z_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/7zip_sdk/C")
set(_7z_sources
  "${_7z_dir}/7zAlloc.c"
  "${_7z_dir}/7zArcIn.c"
  "${_7z_dir}/7zBuf.c"
  "${_7z_dir}/7zCrc.c"
  "${_7z_dir}/7zCrcOpt.c"
  "${_7z_dir}/7zDec.c"
  "${_7z_dir}/7zFile.c"
  "${_7z_dir}/7zStream.c"
  "${_7z_dir}/Alloc.c"
  "${_7z_dir}/Bcj2.c"
  "${_7z_dir}/Bra.c"
  "${_7z_dir}/Bra86.c"
  "${_7z_dir}/CpuArch.c"
  "${_7z_dir}/Delta.c"
  "${_7z_dir}/Lzma2Dec.c"
  "${_7z_dir}/LzmaDec.c"
  "${_7z_dir}/Ppmd7.c"
  "${_7z_dir}/Ppmd7Dec.c"
)
set_source_files_properties(${_7z_sources} PROPERTIES COMPILE_FLAGS "-w")

set(_unrar_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/unrar")
set(_unrar_sources
  "${_unrar_dir}/rar.cpp"
  "${_unrar_dir}/strlist.cpp"
  "${_unrar_dir}/strfn.cpp"
  "${_unrar_dir}/pathfn.cpp"
  "${_unrar_dir}/smallfn.cpp"
  "${_unrar_dir}/global.cpp"
  "${_unrar_dir}/file.cpp"
  "${_unrar_dir}/filefn.cpp"
  "${_unrar_dir}/filcreat.cpp"
  "${_unrar_dir}/archive.cpp"
  "${_unrar_dir}/arcread.cpp"
  "${_unrar_dir}/unicode.cpp"
  "${_unrar_dir}/system.cpp"
  "${_unrar_dir}/crypt.cpp"
  "${_unrar_dir}/crc.cpp"
  "${_unrar_dir}/rawread.cpp"
  "${_unrar_dir}/encname.cpp"
  "${_unrar_dir}/resource.cpp"
  "${_unrar_dir}/match.cpp"
  "${_unrar_dir}/timefn.cpp"
  "${_unrar_dir}/rdwrfn.cpp"
  "${_unrar_dir}/consio.cpp"
  "${_unrar_dir}/options.cpp"
  "${_unrar_dir}/errhnd.cpp"
  "${_unrar_dir}/rarvm.cpp"
  "${_unrar_dir}/secpassword.cpp"
  "${_unrar_dir}/rijndael.cpp"
  "${_unrar_dir}/getbits.cpp"
  "${_unrar_dir}/sha1.cpp"
  "${_unrar_dir}/sha256.cpp"
  "${_unrar_dir}/blake2s.cpp"
  "${_unrar_dir}/hash.cpp"
  "${_unrar_dir}/extinfo.cpp"
  "${_unrar_dir}/extract.cpp"
  "${_unrar_dir}/volume.cpp"
  "${_unrar_dir}/list.cpp"
  "${_unrar_dir}/find.cpp"
  "${_unrar_dir}/unpack.cpp"
  "${_unrar_dir}/headers.cpp"
  "${_unrar_dir}/threadpool.cpp"
  "${_unrar_dir}/rs16.cpp"
  "${_unrar_dir}/cmddata.cpp"
  "${_unrar_dir}/ui.cpp"
  "${_unrar_dir}/filestr.cpp"
  "${_unrar_dir}/scantree.cpp"
  "${_unrar_dir}/dll.cpp"
  "${_unrar_dir}/qopen.cpp"
)
set_source_files_properties(${_unrar_sources} PROPERTIES
  COMPILE_FLAGS "-w -DRARDLL -DSILENT -D_UNIX"
)

set(_browser_fs_sources)
if(MAXHEN_PLATFORM STREQUAL "PS5")
  set(_browser_fs_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/browser_fullscreen")
  set(_browser_fs_sources
    "${_browser_fs_dir}/main.c"
    "${_browser_fs_dir}/hbc_patch.c"
  )
  set_source_files_properties(${_browser_fs_sources} PROPERTIES
    COMPILE_FLAGS "-w -DFULLSCREEN_LIVE_PLAN=0 -DFULLSCREEN_SAFE_SCAN=0 -DDIAG_DEEP=1 -DEXPORT_FIXED_PROFILE=0 -DFULLSCREEN_DEBUG=0 -DPROFILE=0"
  )
endif()

set(_pbs_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/pbs/payload")
set(_pbs_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/pbs_generated")
find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(
  COMMAND "${Python3_EXECUTABLE}" "${_pbs_dir}/embed_assets.py" --out "${_pbs_gen_dir}"
  RESULT_VARIABLE _pbs_gen_res
)
if(NOT _pbs_gen_res EQUAL 0)
  message(FATAL_ERROR "Failed to generate PBS webui.h / banner.h")
endif()
set(_pbs_sources)
if(MAXHEN_PLATFORM STREQUAL "PS5")
  file(GLOB _pbs_ps5_offsets CONFIGURE_DEPENDS "${_pbs_dir}/src/platform/ps5/offset/*.c")
  set(_pbs_sources
    "${_pbs_dir}/src/platform/ps5/main.c"
    "${_pbs_dir}/src/platform/ps5/offset_dump.c"
    "${_pbs_dir}/src/platform/ps5/module_dump.c"
    "${_pbs_dir}/src/platform/ps5/request_template.c"
    "${_pbs_dir}/src/platform/ps5/worker.c"
    "${_pbs_dir}/src/platform/ps4/worker/client.c"
    "${_pbs_dir}/src/platform/ps4/worker/remote.c"
    "${_pbs_dir}/src/common/process/inject.c"
    "${_pbs_dir}/src/common/http/server.c"
    "${_pbs_dir}/src/common/input/controller.c"
    "${_pbs_dir}/src/common/diagnostics/problem_log.c"
    "${_pbs_dir}/src/platform/ps5/session_report.c"
    "${_pbs_dir}/src/platform/ps5/controller.c"
    ${_pbs_ps5_offsets}
  )
  set_source_files_properties(${_pbs_sources} PROPERTIES
    COMPILE_FLAGS "-w -fno-stack-protector -I${_pbs_dir}/src -I${_pbs_gen_dir} -DPBS_PS5_CONTROLLER=1 -DPBS_VERSION_MAJOR=0 -DPBS_VERSION_MINOR=4 -DPBS_VERSION_PATCH=0 -Dmain=pbs_embedded_main"
  )
elseif(MAXHEN_PLATFORM STREQUAL "PS4")
  set(_pbs_sources
    "${_pbs_dir}/src/platform/ps4/main.c"
    "${_pbs_dir}/src/platform/ps4/capture/capture.c"
    "${_pbs_dir}/src/platform/ps4/capture/remote.c"
    "${_pbs_dir}/src/platform/ps4/worker/client.c"
    "${_pbs_dir}/src/platform/ps4/worker/remote.c"
    "${_pbs_dir}/src/platform/ps4/worker/boot.c"
    "${_pbs_dir}/src/platform/ps4/capture/export_reader.c"
    "${_pbs_dir}/src/platform/ps4/system/control.c"
    "${_pbs_dir}/src/common/process/inject.c"
    "${_pbs_dir}/src/common/http/server.c"
    "${_pbs_dir}/src/common/input/controller.c"
    "${_pbs_dir}/src/common/diagnostics/problem_log.c"
    "${_pbs_dir}/src/platform/ps4/system/credentials.c"
    "${_pbs_dir}/src/platform/ps4/system/kernel_write.c"
    "${_pbs_dir}/src/platform/ps4/system/layout.c"
    "${_pbs_dir}/src/platform/ps4/system/layout_runtime.c"
  )
  set_source_files_properties(${_pbs_sources} PROPERTIES
    COMPILE_FLAGS "-w -fno-stack-protector -I${_pbs_dir}/src -I${_pbs_gen_dir} -DPBS_PS4 -DPBS_PS4_CAPTURE_HEIGHT=720 -DPBS_PS4_CAPTURE_FPS=60 -DPBS_PS4_REMOTE_AVCAP=1 -DPBS_PS4_WORKER_BOOT=1 -DPBS_PS4_EXPORTED_READ=1 -DPBS_PS4_DYNAMIC_LAYOUT=1 -DPBS_PS4_CAPTURE_USAGE=0 -DPBS_PS4_IMAGE_PASTE=0 -DPBS_PS4_READ_WAIT_EVENTS=0 -DPBS_PS4_REMOTE_IDLE_RUN=0 -Dmain=pbs_embedded_main"
  )
endif()

set(_zftpd_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/zftpd")
set(_zftpd_sources
  "${_zftpd_dir}/src/platform/pal_network.c"
  "${_zftpd_dir}/src/platform/fileio/basic.c"
  "${_zftpd_dir}/src/platform/fileio/sendfile.c"
  "${_zftpd_dir}/src/platform/fileio/copy.c"
  "${_zftpd_dir}/src/platform/fileio/tree.c"
  "${_zftpd_dir}/src/platform/fileio/directory.c"
  "${_zftpd_dir}/src/platform/pal_alloc.c"
  "${_zftpd_dir}/src/platform/pal_scratch.c"
  "${_zftpd_dir}/src/platform/pal_notification.c"
  "${_zftpd_dir}/src/platform/pal_disc.c"
  "${_zftpd_dir}/src/platform/pal_volume.c"
  "${_zftpd_dir}/src/platform/pal_dns_filter.c"
  "${_zftpd_dir}/src/platform/pal_filesystem.c"
  "${_zftpd_dir}/src/platform/pal_filesystem_psx.c"
  "${_zftpd_dir}/src/platform/pal_resilient_server.c"
  "${_zftpd_dir}/src/ftp/ftp_path.c"
  "${_zftpd_dir}/src/ftp/ftp_server.c"
  "${_zftpd_dir}/src/ftp/ftp_session.c"
  "${_zftpd_dir}/src/ftp/ftp_protocol.c"
  "${_zftpd_dir}/src/ftp/ftp_instance.c"
  "${_zftpd_dir}/src/ftp/ftp_buffer_pool.c"
  "${_zftpd_dir}/src/ftp/ftp_log.c"
  "${_zftpd_dir}/src/ftp/ftp_crypto.c"
  "${_zftpd_dir}/src/ftp/commands/control.c"
  "${_zftpd_dir}/src/ftp/commands/listing.c"
  "${_zftpd_dir}/src/ftp/commands/transfer.c"
  "${_zftpd_dir}/src/ftp/commands/filesystem.c"
  "${_zftpd_dir}/src/ftp/commands/data_connection.c"
  "${_zftpd_dir}/src/ftp/commands/extensions.c"
  "${_zftpd_dir}/src/ftp/commands/information.c"
  "${_zftpd_dir}/src/ftp/commands/transfer_params.c"
)
if(MAXHEN_PLATFORM STREQUAL "PS5")
  list(APPEND _zftpd_sources "${_zftpd_dir}/src/platform/ps5/ps5_fw_offsets.c")
  set_source_files_properties(${_zftpd_sources} PROPERTIES
    COMPILE_FLAGS "-w -I${_zftpd_dir}/include -I${_zftpd_dir}/include/ftp -I${_zftpd_dir}/include/platform -I${_zftpd_dir}/include/platform/ps5 -DPLATFORM_PS5 -DPS5 -DENABLE_PS5_NET_FILTER=0 -DENABLE_ZHTTPD=0"
  )
elseif(MAXHEN_PLATFORM STREQUAL "PS4")
  set_source_files_properties(${_zftpd_sources} PROPERTIES
    COMPILE_FLAGS "-w -I${_zftpd_dir}/include -I${_zftpd_dir}/include/ftp -I${_zftpd_dir}/include/platform -DPLATFORM_PS4 -DPS4 -DENABLE_ZHTTPD=0"
  )
endif()
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/source/daemon_ftp.cpp" PROPERTIES
  COMPILE_FLAGS "-I${_zftpd_dir}/include -I${_zftpd_dir}/include/ftp -I${_zftpd_dir}/include/platform"
)

add_executable(daemon ${_daemon_sources} "${_miniz_c}" "${_sha256_c}" ${_ntfs_sources} ${_7z_sources} ${_unrar_sources} ${_browser_fs_sources} ${_pbs_sources} ${_zftpd_sources})
max_configure_executable(daemon C_STANDARD 11 CXX_STANDARD 20)
target_link_options(daemon PRIVATE -Wl,-z,nostart-stop-gc)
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
  "${_7z_dir}"
  "${_unrar_dir}"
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
