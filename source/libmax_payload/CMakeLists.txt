# MaxHEN user Payload helpers (strict private :9020 + exact PID files)

add_library(max_payload STATIC
  source/payload.c
  source/payload_config.c
)
max_configure_library(max_payload C_STANDARD 11)
target_include_directories(max_payload PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_payload PUBLIC max_proc max_platform PRIVATE max_cjson)
