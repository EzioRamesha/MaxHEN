# MaxHEN platform leaves: fs / log / net / notify

add_library(max_platform STATIC
  source/base64.c
  source/fs.c
  source/tree.c
  source/log.c
  source/net.c
  source/notify.c
  source/notify_i18n.c
  source/sha1.c
  source/runtime_bins.c
)
max_configure_library(max_platform C_STANDARD 11)
max_add_i18n_catalog(
  TARGET max_platform
  CATALOG notifications
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/notify_i18n_catalog.inc"
)
target_include_directories(max_platform
  PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_link_libraries(max_platform PUBLIC max_cjson)
