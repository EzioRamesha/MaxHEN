cmake_minimum_required(VERSION 3.20)

project(MaxHEN C CXX ASM)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(MAXHEN_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
set(PROJECT_ROOT "${MAXHEN_SOURCE_DIR}")
get_filename_component(MAXHEN_ROOT "${MAXHEN_SOURCE_DIR}/.." ABSOLUTE)

set(MAXHEN_PLATFORM "PS5" CACHE STRING "Target console platform (PS5 or PS4)")
set_property(CACHE MAXHEN_PLATFORM PROPERTY STRINGS PS5 PS4)
if(NOT MAXHEN_PLATFORM STREQUAL "PS5" AND NOT MAXHEN_PLATFORM STREQUAL "PS4")
	message(FATAL_ERROR "MAXHEN_PLATFORM must be PS5 or PS4 (got: ${MAXHEN_PLATFORM})")
endif()

set(MAXHEN_THIRD_PARTY_DIR "${MAXHEN_ROOT}/third_party" CACHE PATH
	"Third-party dependency source directory")
set(MAXHEN_COMMON_DIR "${MAXHEN_SOURCE_DIR}/common")
set(MAXHEN_PS5_STUB_DIR "${MAXHEN_SOURCE_DIR}/platform/ps5/stubs")
set(MAXHEN_PS4_STUB_DIR "${MAXHEN_SOURCE_DIR}/platform/ps4/stubs")
set(MAXHEN_GENERATED_INCLUDE_DIR "${CMAKE_BINARY_DIR}/generated/include")
set(MAXHEN_VERSION_HEADER
	"${MAXHEN_GENERATED_INCLUDE_DIR}/max/version.h")

list(APPEND CMAKE_MODULE_PATH "${MAXHEN_SOURCE_DIR}/cmake")
include(MaxTarget)

# ---------------------------------------------------------------------------
# Artifact layout
#   ${CMAKE_BINARY_DIR}/bin  — ELFs (daemon, util, bootstrapper, MaxHEN, …)
#   ${CMAKE_BINARY_DIR}/lib  — built static libs (libmax_*, …)
# PS5 system-library stubs stay under source/platform/ps5/stubs.
# ---------------------------------------------------------------------------
set(MAXHEN_OUT_BIN "${CMAKE_BINARY_DIR}/bin" CACHE PATH "ELF output directory")
set(MAXHEN_OUT_LIB "${CMAKE_BINARY_DIR}/lib" CACHE PATH "Built static-lib output directory")

file(MAKE_DIRECTORY "${MAXHEN_OUT_BIN}" "${MAXHEN_OUT_LIB}")

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${MAXHEN_OUT_BIN}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${MAXHEN_OUT_LIB}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${MAXHEN_OUT_LIB}")

max_define_base_targets()

# Re-evaluate Git state on every build. The script preserves the header mtime
# when the version is unchanged, so incremental compilation remains cheap.
add_custom_target(max_version
	COMMAND "${CMAKE_COMMAND}"
		"-DREPO_ROOT=${MAXHEN_ROOT}"
		"-DOUTPUT_FILE=${MAXHEN_VERSION_HEADER}"
		-P "${MAXHEN_SOURCE_DIR}/cmake/GenerateVersionHeader.cmake"
	BYPRODUCTS "${MAXHEN_VERSION_HEADER}"
	COMMENT "Generating MaxHEN build version"
	VERBATIM
)

# Shared vendored C/common helpers compiled once instead of per-consumer.
set(_max_cjson_src "${MAXHEN_THIRD_PARTY_DIR}/cjson/cJSON.cpp")
set_source_files_properties("${_max_cjson_src}" PROPERTIES
	LANGUAGE C
	COMPILE_OPTIONS "-Wno-unreachable-code-generic-assoc"
)
add_library(max_cjson STATIC "${_max_cjson_src}")
max_configure_library(max_cjson C_STANDARD 11)
target_include_directories(max_cjson PUBLIC
	"${MAXHEN_THIRD_PARTY_DIR}/cjson"
)

add_library(max_elfldr_remote STATIC
	"${MAXHEN_COMMON_DIR}/elfldr_remote.c"
)
max_configure_library(max_elfldr_remote C_STANDARD 11)
target_compile_options(max_elfldr_remote PRIVATE
	$<$<CONFIG:Release>:-Os -DNDEBUG>
)

add_library(max_x64_reloc STATIC
	"${MAXHEN_SOURCE_DIR}/libmax_detour/source/hde64.cpp"
	"${MAXHEN_SOURCE_DIR}/libmax_detour/source/x64_relocator.cpp"
)
max_configure_library(max_x64_reloc C_STANDARD 11 CXX_STANDARD 20 NO_EXCEPTIONS)
target_include_directories(max_x64_reloc PUBLIC
	"${MAXHEN_SOURCE_DIR}/libmax_detour/include"
)

# Core libraries (PS5 full suite; PS4 incrementally enabled during port)
add_subdirectory(libmax_platform)
add_subdirectory(libmax_proc)
add_subdirectory(libmax_ready)
add_subdirectory(libmax_settings)
add_subdirectory(libmax_ipc)
add_subdirectory(libmax_conflict)
add_subdirectory(libmax_payload)
add_subdirectory(libmax_rtld)
add_subdirectory(libmax_detour)
add_subdirectory(libmax_fps)
add_subdirectory(libmax_lifecycle)
add_subdirectory(libmax_patch)
add_subdirectory(libmax_plugin_ui)
add_subdirectory(libmax_plugin_bridge)
add_subdirectory(libmax_plugin_session)
add_subdirectory(libmax_plugin_manager)
add_subdirectory(libmax_elfldr)
add_subdirectory(libmax_sprx)

if(MAXHEN_PLATFORM STREQUAL "PS5")
	add_subdirectory(libNineS)

	# Executables & payloads
	add_subdirectory(max_elfldr_server)
	add_subdirectory(shellui)
	add_subdirectory(util)
	add_subdirectory(daemon)
	add_subdirectory(bootstrapper)
	add_subdirectory(unpacker)
else()
	# PS4 executables: shellui.elf + daemon.elf + MaxHEN-PS4.elf
	add_subdirectory(shellui)
	add_subdirectory(daemon)
	add_subdirectory(bootstrapper)
endif()
