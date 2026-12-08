file(GLOB _util_sources CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/cheats/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/cheats/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/cheats/sync/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)
file(GLOB _util_cheat_support_sources CONFIGURE_DEPENDS
  "${MAXHEN_THIRD_PARTY_DIR}/cheat_support/*.c"
)

add_executable(util ${_util_sources} ${_util_cheat_support_sources})
max_configure_executable(util C_STANDARD 11 CXX_STANDARD 20)
target_compile_options(util PRIVATE
  -Wno-unused-const-variable
  -Wno-deprecated-declarations
)

set(MAX_CURL_ROOT "${PS5_PAYLOAD_SDK}/target/user/homebrew")
set(MAX_CURL_CA_BUNDLE "${MAX_CURL_ROOT}/etc/ca-bundle.crt")
if(NOT EXISTS "${MAX_CURL_ROOT}/include/curl/curl.h" OR
   NOT EXISTS "${MAX_CURL_ROOT}/lib/libcurl.a" OR
   NOT EXISTS "${MAX_CURL_CA_BUNDLE}")
  message(FATAL_ERROR
    "PS5 payload SDK libcurl and CA bundle are required for cheat catalog HTTP "
    "(looked in ${MAX_CURL_ROOT}).")
endif()

# CBC for MC4 / ShnExt AES; CA bundle embedded via .incbin.
target_compile_definitions(util PRIVATE
  CBC=1
  CURL_STATICLIB
  MAX_CURL_CA_BUNDLE="${MAX_CURL_CA_BUNDLE}"
)
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/cheats/sync/http_transport_ps5.cpp"
  PROPERTIES OBJECT_DEPENDS "${MAX_CURL_CA_BUNDLE}"
)

target_include_directories(util PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${MAXHEN_THIRD_PARTY_DIR}/cheat_support"
  "${MAXHEN_THIRD_PARTY_DIR}/keystone/include"
)
target_include_directories(util SYSTEM PRIVATE "${MAX_CURL_ROOT}/include")
target_link_directories(util PRIVATE
  "${MAXHEN_THIRD_PARTY_DIR}/keystone/lib"
  "${MAX_CURL_ROOT}/lib"
  "${PS5_PAYLOAD_SDK}/target/lib"
)
target_link_libraries(util PRIVATE
  max_patch
  max_ipc
  max_settings
  max_proc
  max_platform
  max_payload
  max_ready
  max_elfldr_remote
  keystone
  SceSystemService
  SceUserService
  SceNotification
  SceNetCtl
  SceNet
  kernel_sys
  curl
  psl
  ssl
  crypto
  zstd
  z
)

set_source_files_properties(
  ${_util_cheat_support_sources}
  "${CMAKE_CURRENT_SOURCE_DIR}/source/cheats/sync/zip_archive.cpp"
  PROPERTIES COMPILE_OPTIONS "-Wno-error;-Wno-unused-function;-Wno-sign-compare;-Wno-unused-parameter"
)
file(GLOB _util_cheat_c_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/source/cheats/*.c")
set_source_files_properties(${_util_cheat_c_sources} PROPERTIES
  COMPILE_OPTIONS "-Wno-error;-Wno-unused-parameter;-Wno-sign-compare"
)
