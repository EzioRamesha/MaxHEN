if(MAXHEN_PLATFORM STREQUAL "PS4")
  add_executable(shellui
    "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_shellui_entry.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_shellui_audio.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ps5_settings_ui.cpp"
  )
  max_configure_executable(shellui C_STANDARD 11 CXX_STANDARD 20)
  target_include_directories(shellui PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  )
  add_dependencies(shellui max_version)
  target_link_libraries(shellui PRIVATE
    max_detour
    max_x64_reloc
    max_proc
    max_platform
    max_settings
    max_ipc
  )
  return()
endif()

file(GLOB _shellui_sources CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)

add_executable(shellui ${_shellui_sources}
  "${MAXHEN_SOURCE_DIR}/libmax_fps/source/fps_dce.cpp"
)
max_configure_executable(shellui C_STANDARD 11 CXX_STANDARD 20)
max_add_i18n_catalog(
  TARGET shellui
  CATALOG toolbox
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/toolbox_i18n_catalog.inc"
)

# A/B: disable HomeUI top-nav Hermes patch without editing sources.
#   cmake -DMAXHEN_SHELLUI_HOMEUI_TOP_NAV_PATCH=OFF ...
option(MAXHEN_SHELLUI_HOMEUI_TOP_NAV_PATCH
  "Patch HomeUI top-nav Fps slot into MaxHEN entry" ON)
if(NOT MAXHEN_SHELLUI_HOMEUI_TOP_NAV_PATCH)
  target_compile_definitions(shellui PRIVATE SHELLUI_HOMEUI_TOP_NAV_PATCH=0)
  message(STATUS "shellui: HomeUI top-nav patch DISABLED")
endif()

target_compile_options(shellui PRIVATE
  -Wno-nested-anon-types
  -Wno-gnu-anonymous-struct
  -Wno-zero-length-array
)
target_include_directories(shellui PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_BINARY_DIR}/generated"
  "${MAXHEN_SOURCE_DIR}/libmax_fps/include"
  "${MAXHEN_THIRD_PARTY_DIR}/sha1"
)
add_dependencies(shellui max_version)
target_link_libraries(shellui PRIVATE
  max_payload
  max_detour
  max_proc
  max_platform
  max_ipc
  max_settings
  max_ready
  max_plugin_ui
  max_plugin_bridge
  max_plugin_manager
  SceRegMgr
  SceSystemService
  SceUserService
  SceNetCtl
  SceAudioOut
)
