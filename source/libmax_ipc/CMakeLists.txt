# MaxHEN shared IPC client (injectee-side: shellui)

add_library(max_ipc STATIC
  source/ipc_client.cpp
  source/ipc_router.cpp
  source/ipc_server.cpp
)
max_configure_library(max_ipc C_STANDARD 11 CXX_STANDARD 20 NO_EXCEPTIONS C_G0)
target_include_directories(max_ipc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(max_ipc PUBLIC max_platform PRIVATE max_cjson)
