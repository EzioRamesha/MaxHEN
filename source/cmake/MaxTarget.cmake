# MaxHEN shared CMake helpers and base PS5 interface targets.
#
# All first-party modules share target-based defaults via:
#   max_define_base_targets()
#   max_configure_library(<target> ...)
#   max_configure_executable(<target> ...)
#   max_add_i18n_catalog(TARGET <t> CATALOG <name> OUTPUT <inc>)
#   max_strip_debug(<target>)

include_guard(GLOBAL)

# Define shared PS5 interface targets and verify the Clang toolchain once.
function(max_define_base_targets)
	if(TARGET max_ps5_base)
		return()
	endif()

	get_property(_max_langs GLOBAL PROPERTY ENABLED_LANGUAGES)
	if("CXX" IN_LIST _max_langs)
		set(_max_compiler_id "${CMAKE_CXX_COMPILER_ID}")
	else()
		set(_max_compiler_id "${CMAKE_C_COMPILER_ID}")
	endif()
	if(NOT "${_max_compiler_id}" MATCHES "[Cc]lang")
		message(FATAL_ERROR
			"MaxHEN must be built with Clang (got: ${_max_compiler_id})")
	endif()

	if(NOT DEFINED MAXHEN_PLATFORM)
		set(MAXHEN_PLATFORM "PS5")
	endif()

	add_library(max_ps5_base INTERFACE)
	add_library(max_platform_base ALIAS max_ps5_base)

	if(MAXHEN_PLATFORM STREQUAL "PS4")
		if(NOT DEFINED PS4_PAYLOAD_SDK AND DEFINED ENV{PS4_PAYLOAD_SDK})
			set(PS4_PAYLOAD_SDK "$ENV{PS4_PAYLOAD_SDK}")
		endif()
		set(_max_arch "btver2")
		target_compile_options(max_ps5_base INTERFACE
			--target=x86_64-scei-ps4
		)
		target_compile_definitions(max_ps5_base INTERFACE
			__ORBIS__
			PS4
			$<$<NOT:$<CONFIG:Release>>:DEBUG>
		)
		if(DEFINED PS4_PAYLOAD_SDK)
			target_include_directories(max_ps5_base SYSTEM INTERFACE
				"${PS4_PAYLOAD_SDK}"
				"${PS4_PAYLOAD_SDK}/include"
				"${PS4_PAYLOAD_SDK}/target/include"
			)
		endif()
		target_link_directories(max_ps5_base INTERFACE
			"${MAXHEN_OUT_LIB}"
			"${MAXHEN_PS4_STUB_DIR}"
		)
	else()
		set(_max_arch "znver2")
		target_compile_options(max_ps5_base INTERFACE
			--target=x86_64-sie-ps5
		)
		target_compile_definitions(max_ps5_base INTERFACE
			PPR
			PS5
			$<$<NOT:$<CONFIG:Release>>:DEBUG>
		)
		target_include_directories(max_ps5_base SYSTEM INTERFACE
			"${PS5_PAYLOAD_SDK}"
			"${PS5_PAYLOAD_SDK}/include"
		)
		target_link_directories(max_ps5_base INTERFACE
			"${MAXHEN_OUT_LIB}"
			"${MAXHEN_PS5_STUB_DIR}"
		)
	endif()

	set(MAXHEN_TARGET_ARCH "${_max_arch}" PARENT_SCOPE)

	if(DEFINED MAXHEN_GENERATED_INCLUDE_DIR)
		target_include_directories(max_ps5_base BEFORE INTERFACE
			"${MAXHEN_GENERATED_INCLUDE_DIR}"
		)
	endif()
	target_include_directories(max_ps5_base INTERFACE
		"${MAXHEN_SOURCE_DIR}/include"
	)

	add_library(max_ps5_gc_sections INTERFACE)
	target_compile_options(max_ps5_gc_sections INTERFACE
		-ffunction-sections
		-fdata-sections
	)
	target_link_options(max_ps5_gc_sections INTERFACE
		"-Wl,--gc-sections"
		"-Wl,--icf=safe"
	)
endfunction()

function(_max_apply_standards target)
	cmake_parse_arguments(_std "" "C_STANDARD;CXX_STANDARD" "" ${ARGN})
	if(DEFINED _std_C_STANDARD)
		set_target_properties(${target} PROPERTIES
			C_STANDARD ${_std_C_STANDARD}
			C_STANDARD_REQUIRED ON
		)
	endif()
	if(DEFINED _std_CXX_STANDARD)
		set_target_properties(${target} PROPERTIES
			CXX_STANDARD ${_std_CXX_STANDARD}
			CXX_STANDARD_REQUIRED ON
			CXX_EXTENSIONS ON
		)
	endif()
endfunction()

# Drop DWARF sections from a linked ELF. Keeps the on-device payload small;
# the unstripped object files stay in the build tree for symbolication.
function(max_strip_debug target)
	add_custom_command(TARGET ${target} POST_BUILD
		COMMAND ${CMAKE_OBJCOPY}
			--remove-section .debug_info --remove-section .debug_abbrev
			--remove-section .debug_line --remove-section .debug_str
			--remove-section .debug_loc --remove-section .debug_aranges
			--remove-section .debug_ranges --remove-section .debug_pubnames
			--remove-section .debug_pubtypes --remove-section .debug_frame
			--strip-unneeded $<TARGET_FILE:${target}>
		COMMENT "Stripping debugging information from ${target}"
	)
endfunction()

# Configure a first-party static (or object) library target.
#
# Usage:
#   max_configure_library(<target>
#     [C_STANDARD <n>] [CXX_STANDARD <n>]
#     [PROFILE <standard|nostdlib_c|sprx>]
#     [NO_EXCEPTIONS] [C_G0])
function(max_configure_library target)
	cmake_parse_arguments(_lib
		"NO_EXCEPTIONS;C_G0"
		"C_STANDARD;CXX_STANDARD;PROFILE"
		""
		${ARGN}
	)
	if(NOT DEFINED _lib_PROFILE)
		set(_lib_PROFILE "standard")
	endif()

	_max_apply_standards(${target} ${ARGN})

	get_target_property(_type ${target} TYPE)
	if(NOT _type STREQUAL "OBJECT_LIBRARY")
		set_target_properties(${target} PROPERTIES OUTPUT_NAME "${target}")
	endif()

	target_link_libraries(${target} PUBLIC max_ps5_base)

	if(_lib_PROFILE STREQUAL "standard")
		target_compile_options(${target} PRIVATE
			-march=${MAXHEN_TARGET_ARCH}
			-fPIC
			-fstack-protector-all
			$<$<NOT:$<CONFIG:Release>>:-O2>
			-Wall
			-Wextra
			-Werror
		)
		if(_lib_NO_EXCEPTIONS)
			target_compile_options(${target} PRIVATE
				$<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
			)
		endif()
		if(_lib_C_G0)
			target_compile_options(${target} PRIVATE
				$<$<COMPILE_LANGUAGE:C>:-g0>
			)
		endif()
	elseif(_lib_PROFILE STREQUAL "nostdlib_c")
		target_compile_definitions(${target} PRIVATE
			_POSIX_SOURCE
			_POSIX_C_SOURCE=200112
			__BSD_VISIBLE=1
			__XSI_VISIBLE=500
		)
		target_compile_options(${target} PRIVATE
			-march=${MAXHEN_TARGET_ARCH}
			-fno-builtin
			-nostdlib
			-fPIC
			-gfull
			-O3
			-Wall
		)
	elseif(_lib_PROFILE STREQUAL "sprx")
		target_link_libraries(${target} PRIVATE max_ps5_gc_sections)
		target_compile_options(${target} PRIVATE
			-gfull
			-gdwarf-2
			-pedantic
			-pedantic-errors
			-Wall
			-Werror
			-fPIC
			$<$<CONFIG:Release>:-Os -DNDEBUG>
		)
	else()
		message(FATAL_ERROR "Unknown library profile '${_lib_PROFILE}' for ${target}")
	endif()
endfunction()

# Configure a first-party PS5 ELF executable target.
#
# Usage:
#   max_configure_executable(<target>
#     [C_STANDARD <n>] [CXX_STANDARD <n>] [OUTPUT_NAME <name>]
#     [NO_GC_SECTIONS] [NO_CXX_PEDANTIC] [RELEASE_O3] [NO_STRIP])
function(max_configure_executable target)
	cmake_parse_arguments(_exe
		"NO_GC_SECTIONS;NO_CXX_PEDANTIC;RELEASE_O3;NO_STRIP"
		"C_STANDARD;CXX_STANDARD;OUTPUT_NAME"
		""
		${ARGN}
	)
	if(NOT DEFINED _exe_OUTPUT_NAME)
		set(_exe_OUTPUT_NAME "${target}.elf")
	endif()

	_max_apply_standards(${target} ${ARGN})
	set_target_properties(${target} PROPERTIES OUTPUT_NAME "${_exe_OUTPUT_NAME}")

	target_link_libraries(${target} PRIVATE max_ps5_base)
	if(NOT _exe_NO_GC_SECTIONS)
		target_link_libraries(${target} PRIVATE max_ps5_gc_sections)
	endif()

	target_compile_options(${target} PRIVATE
		-march=${MAXHEN_TARGET_ARCH}
		-fPIC
		-fPIE
		-fstack-protector-all
		-Wall
		-Werror
		-Wno-keyword-macro
	)
	if(NOT _exe_NO_CXX_PEDANTIC)
		target_compile_options(${target} PRIVATE
			$<$<COMPILE_LANGUAGE:CXX>:-gfull -gdwarf-2 -pedantic -pedantic-errors>
		)
	endif()
	if(NOT _exe_RELEASE_O3)
		target_compile_options(${target} PRIVATE
			$<$<CONFIG:Release>:-Os -DNDEBUG>
		)
	endif()

	if(NOT _exe_NO_STRIP)
		max_strip_debug(${target})
	endif()
endfunction()

# Generate an i18n catalog include file from source/i18n/*.json and attach it to target.
function(max_add_i18n_catalog)
	cmake_parse_arguments(_i18n "" "TARGET;CATALOG;OUTPUT" "" ${ARGN})
	if(NOT DEFINED _i18n_TARGET OR NOT DEFINED _i18n_CATALOG OR NOT DEFINED _i18n_OUTPUT)
		message(FATAL_ERROR "max_add_i18n_catalog requires TARGET, CATALOG, and OUTPUT")
	endif()

	find_package(Python3 REQUIRED COMPONENTS Interpreter)

	set(_i18n_dir "${MAXHEN_SOURCE_DIR}/i18n")
	file(GLOB _locale_json CONFIGURE_DEPENDS "${_i18n_dir}/*.json")
	get_filename_component(_out_dir "${_i18n_OUTPUT}" DIRECTORY)

	add_custom_command(
		OUTPUT "${_i18n_OUTPUT}"
		COMMAND ${CMAKE_COMMAND} -E make_directory "${_out_dir}"
		COMMAND "${Python3_EXECUTABLE}" "${_i18n_dir}/generate_catalog.py"
			--locales-dir "${_i18n_dir}"
			--catalog "${_i18n_CATALOG}"
			--output "${_i18n_OUTPUT}"
		DEPENDS
			"${_i18n_dir}/generate_catalog.py"
			${_locale_json}
		COMMENT "Generating ${_i18n_CATALOG} i18n catalog"
		VERBATIM
	)
	set(_gen_target "${_i18n_TARGET}_i18n_catalog")
	add_custom_target(${_gen_target} DEPENDS "${_i18n_OUTPUT}")
	add_dependencies(${_i18n_TARGET} ${_gen_target})
endfunction()
