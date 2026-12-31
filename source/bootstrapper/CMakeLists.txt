if(MAXHEN_PLATFORM STREQUAL "PS4")
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(_ps4_shellui_elf "${MAXHEN_OUT_BIN}/shellui.elf")
  set(_ps4_daemon_elf "${MAXHEN_OUT_BIN}/daemon.elf")
  set(_ps4_shellui_lzma "${_ps4_shellui_elf}.lzma")
  set(_ps4_daemon_lzma "${_ps4_daemon_elf}.lzma")
  set(_ps4_lzma_c "${MAXHEN_THIRD_PARTY_DIR}/7zip_sdk/C/LzmaDec.c")
  set_source_files_properties("${_ps4_lzma_c}" PROPERTIES
    LANGUAGE C
    COMPILE_OPTIONS "-Wno-unused-parameter;-Wno-sign-compare;-Wno-pedantic"
  )

  add_custom_command(
    OUTPUT "${_ps4_shellui_lzma}"
    COMMAND "${Python3_EXECUTABLE}" "${MAXHEN_ROOT}/scripts/pack_bootstrapper.py"
      --input "${_ps4_shellui_elf}"
    DEPENDS shellui "${_ps4_shellui_elf}"
    COMMENT "LZMA-compressing PS4 shellui.elf"
    VERBATIM
  )
  add_custom_command(
    OUTPUT "${_ps4_daemon_lzma}"
    COMMAND "${Python3_EXECUTABLE}" "${MAXHEN_ROOT}/scripts/pack_bootstrapper.py"
      --input "${_ps4_daemon_elf}"
    DEPENDS daemon "${_ps4_daemon_elf}"
    COMMENT "LZMA-compressing PS4 daemon.elf"
    VERBATIM
  )

  add_executable(MaxHEN-PS4
    "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_bin_entry.S"
    "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_bootstrapper.cpp"
    "${_ps4_lzma_c}"
  )
  max_configure_executable(MaxHEN-PS4
    C_STANDARD 11
    CXX_STANDARD 20
    OUTPUT_NAME "MaxHEN-PS4.elf"
  )
  # Ensure _bin_entry stays at VMA 0x0 and is never discarded by --gc-sections,
  # so raw flat-BIN loaders (WebKit/Vue/BinLoader :9090) and elfldr (:9021)
  # both enter via _bin_entry -> _start.
  target_link_options(MaxHEN-PS4 PRIVATE
    "-Wl,-e,_bin_entry"
  )
  set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_bootstrapper.cpp"
    PROPERTIES OBJECT_DEPENDS "${_ps4_shellui_lzma};${_ps4_daemon_lzma}"
  )
  target_include_directories(MaxHEN-PS4 PRIVATE
    "${MAXHEN_THIRD_PARTY_DIR}/7zip_sdk/C"
  )
  target_compile_definitions(MaxHEN-PS4 PRIVATE
    MAXHEN_PS4_SHELLUI_LZMA="${_ps4_shellui_lzma}"
    MAXHEN_PS4_DAEMON_LZMA="${_ps4_daemon_lzma}"
  )
  target_link_libraries(MaxHEN-PS4 PRIVATE
    max_proc
    max_platform
    max_settings
    max_elfldr
    max_elfldr_remote
  )
  add_dependencies(MaxHEN-PS4 max_version shellui daemon)

  set(_ps4_bootstrapper_elf "${MAXHEN_OUT_BIN}/MaxHEN-PS4.elf")
  set(_ps4_bootstrapper_lzma "${_ps4_bootstrapper_elf}.lzma")
  add_custom_command(
    OUTPUT "${_ps4_bootstrapper_lzma}"
    COMMAND "${Python3_EXECUTABLE}" "${MAXHEN_ROOT}/scripts/pack_bootstrapper.py"
      --input "${_ps4_bootstrapper_elf}"
    DEPENDS MaxHEN-PS4 "${_ps4_bootstrapper_elf}"
    COMMENT "LZMA-compressing PS4 MaxHEN-PS4.elf"
    VERBATIM
  )

  set(_ps4_flat_blob_s "${CMAKE_CURRENT_BINARY_DIR}/generated/ps4_flat_bin_blob.S")
  file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")

  set(_ps4_elfldr_lzma "")
  set(_ps4_elfldr_asm "")
  set(_ps4_elfldr_dep "")
  set(_ps4_elfldr_def 0)
  if(DEFINED PS4_ELFLDR_BIN AND EXISTS "${PS4_ELFLDR_BIN}")
    set(_ps4_elfldr_lzma "${CMAKE_CURRENT_BINARY_DIR}/generated/elfldr.bin.lzma")
    add_custom_command(
      OUTPUT "${_ps4_elfldr_lzma}"
      COMMAND "${Python3_EXECUTABLE}" -c
        "import lzma,sys; open(sys.argv[2],'wb').write(lzma.compress(open(sys.argv[1],'rb').read(),format=lzma.FORMAT_ALONE,preset=9|lzma.PRESET_EXTREME))"
        "${PS4_ELFLDR_BIN}" "${_ps4_elfldr_lzma}"
      DEPENDS "${PS4_ELFLDR_BIN}"
      COMMENT "LZMA-compressing PS4 elfldr.bin"
      VERBATIM
    )
    set(_ps4_elfldr_asm
      ".globl ps4_elfldr_lzma_start\n"
      ".hidden ps4_elfldr_lzma_start\n"
      ".align 16\n"
      "ps4_elfldr_lzma_start:\n"
      ".incbin \"${_ps4_elfldr_lzma}\"\n"
      ".globl ps4_elfldr_lzma_end\n"
      ".hidden ps4_elfldr_lzma_end\n"
      "ps4_elfldr_lzma_end:\n"
    )
    set(_ps4_elfldr_dep "${_ps4_elfldr_lzma}")
    set(_ps4_elfldr_def 1)
  endif()

  file(WRITE "${_ps4_flat_blob_s}"
    ".section .rodata.maxhen_blob, \"a\", @progbits\n"
    ".globl maxhen_elf_lzma_start\n"
    ".hidden maxhen_elf_lzma_start\n"
    ".align 16\n"
    "maxhen_elf_lzma_start:\n"
    ".incbin \"${_ps4_bootstrapper_lzma}\"\n"
    ".globl maxhen_elf_lzma_end\n"
    ".hidden maxhen_elf_lzma_end\n"
    "maxhen_elf_lzma_end:\n"
    ${_ps4_elfldr_asm}
  )
  set_source_files_properties("${_ps4_flat_blob_s}" PROPERTIES
    OBJECT_DEPENDS "${_ps4_bootstrapper_lzma};${_ps4_elfldr_dep}"
  )

  add_library(MaxHEN-PS4-bin-objs OBJECT
    "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_flat_bin.c"
    "${_ps4_flat_blob_s}"
    "${_ps4_lzma_c}"
  )
  set_target_properties(MaxHEN-PS4-bin-objs PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
  )
  target_include_directories(MaxHEN-PS4-bin-objs PRIVATE
    "${MAXHEN_THIRD_PARTY_DIR}/7zip_sdk/C"
  )
  if(DEFINED PS4_PAYLOAD_SDK)
    target_include_directories(MaxHEN-PS4-bin-objs SYSTEM PRIVATE
      "${PS4_PAYLOAD_SDK}/include"
      "${PS4_PAYLOAD_SDK}/target/include"
    )
  endif()
  target_compile_definitions(MaxHEN-PS4-bin-objs PRIVATE
    _7ZIP_ST
    MAXHEN_HAS_EMBEDDED_ELFLDR=${_ps4_elfldr_def}
  )
  target_compile_options(MaxHEN-PS4-bin-objs PRIVATE
    --target=x86_64-scei-ps4
    -march=btver2
    -ffreestanding
    -fno-builtin
    -fno-stack-protector
    -fPIC
    -O2
    -Wall
    -Wextra
    -Werror
  )

  find_program(PS4_LLD_EXECUTABLE NAMES ld.lld ld.lld-18 REQUIRED)
  set(_ps4_bin_elf "${MAXHEN_OUT_BIN}/MaxHEN-PS4-bin.elf")
  add_custom_command(
    OUTPUT "${_ps4_bin_elf}"
    COMMAND "${PS4_LLD_EXECUTABLE}"
      -T "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_flat_bin.ld"
      -e _start
      -o "${_ps4_bin_elf}"
      $<TARGET_OBJECTS:MaxHEN-PS4-bin-objs>
    DEPENDS
      MaxHEN-PS4-bin-objs
      "${CMAKE_CURRENT_SOURCE_DIR}/ps4/ps4_flat_bin.ld"
    COMMENT "Linking freestanding PS4 flat-BIN stub MaxHEN-PS4-bin.elf"
    COMMAND_EXPAND_LISTS
    VERBATIM
  )
  add_custom_target(MaxHEN-PS4-bin ALL DEPENDS "${_ps4_bin_elf}")
  return()
endif()

# SVG menu icons are the source of truth. Rasterize them into the build tree so
# editing an icon cannot leave a stale checked-in PNG embedded in bootstrapper.
set(_icon_source_dir "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons")
set(_icon_output_dir "${CMAKE_CURRENT_BINARY_DIR}/generated/assets")
file(GLOB _icon_svg_files CONFIGURE_DEPENDS "${_icon_source_dir}/icon_xml_*.svg")

find_program(RSVG_CONVERT_EXECUTABLE NAMES rsvg-convert)
if(NOT RSVG_CONVERT_EXECUTABLE)
  find_program(IMAGEMAGICK_EXECUTABLE NAMES magick convert)
endif()
set(_apple_svg2png_bin "")
if(NOT RSVG_CONVERT_EXECUTABLE AND NOT IMAGEMAGICK_EXECUTABLE AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
  find_program(HOST_APPLE_CLANG NAMES clang PATHS /usr/bin NO_DEFAULT_PATH)
  if(HOST_APPLE_CLANG)
    set(_apple_svg2png_src "${CMAKE_CURRENT_BINARY_DIR}/generated/svg2png.m")
    set(_apple_svg2png_bin "${CMAKE_CURRENT_BINARY_DIR}/generated/svg2png")
    file(WRITE "${_apple_svg2png_src}"
"#import <AppKit/AppKit.h>\n"
"int main(int argc, char **argv) {\n"
"  if (argc != 3) return 1;\n"
"  @autoreleasepool {\n"
"    NSImage *img = [[NSImage alloc] initWithContentsOfFile:[NSString stringWithUTF8String:argv[1]]];\n"
"    if (!img || !img.valid) return 2;\n"
"    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc]\n"
"        initWithBitmapDataPlanes:NULL pixelsWide:128 pixelsHigh:128\n"
"        bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO\n"
"        colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:0];\n"
"    [NSGraphicsContext saveGraphicsState];\n"
"    [NSGraphicsContext setCurrentContext:[NSGraphicsContext graphicsContextWithBitmapImageRep:rep]];\n"
"    [img drawInRect:NSMakeRect(0, 0, 128, 128) fromRect:NSZeroRect\n"
"          operation:NSCompositingOperationSourceOver fraction:1.0];\n"
"    [NSGraphicsContext restoreGraphicsState];\n"
"    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];\n"
"    if (![png writeToFile:[NSString stringWithUTF8String:argv[2]] atomically:YES]) return 3;\n"
"  }\n"
"  return 0;\n"
"}\n")
    add_custom_command(
      OUTPUT "${_apple_svg2png_bin}"
      COMMAND "${HOST_APPLE_CLANG}" -O2 -framework AppKit "${_apple_svg2png_src}" -o "${_apple_svg2png_bin}"
      DEPENDS "${_apple_svg2png_src}"
      COMMENT "Building host macOS AppKit SVG rasterizer"
      VERBATIM
    )
  endif()
endif()
if(NOT RSVG_CONVERT_EXECUTABLE AND NOT IMAGEMAGICK_EXECUTABLE AND NOT _apple_svg2png_bin)
  message(FATAL_ERROR
    "SVG icon conversion requires rsvg-convert (preferred), ImageMagick, or macOS AppKit")
endif()

set(_generated_icon_files)
foreach(_svg_file IN LISTS _icon_svg_files)
  get_filename_component(_icon_name "${_svg_file}" NAME_WE)
  set(_png_file "${_icon_output_dir}/${_icon_name}.png")
  if(RSVG_CONVERT_EXECUTABLE)
    add_custom_command(
      OUTPUT "${_png_file}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_icon_output_dir}"
      COMMAND "${RSVG_CONVERT_EXECUTABLE}" --width 128 --height 128
        --output "${_png_file}" "${_svg_file}"
      DEPENDS "${_svg_file}"
      COMMENT "Rasterizing ${_icon_name}.svg"
      VERBATIM
    )
  elseif(IMAGEMAGICK_EXECUTABLE)
    add_custom_command(
      OUTPUT "${_png_file}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_icon_output_dir}"
      COMMAND "${IMAGEMAGICK_EXECUTABLE}" -background none "${_svg_file}"
        -resize 128x128 "${_png_file}"
      DEPENDS "${_svg_file}"
      COMMENT "Rasterizing ${_icon_name}.svg"
      VERBATIM
    )
  else()
    add_custom_command(
      OUTPUT "${_png_file}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_icon_output_dir}"
      COMMAND "${_apple_svg2png_bin}" "${_svg_file}" "${_png_file}"
      DEPENDS "${_svg_file}" "${_apple_svg2png_bin}"
      COMMENT "Rasterizing ${_icon_name}.svg (AppKit)"
      VERBATIM
    )
  endif()
  list(APPEND _generated_icon_files "${_png_file}")
endforeach()

# These raster-only icons do not have SVG sources. Copy them into the same
# generated directory so daemon.c has one stable asset location.
foreach(_raster_icon IN ITEMS
    icon_xml_author_avatar.png
    icon_xml_donator_ljf.png
    icon_xml_donator_szx.png
    icon_xml_donator_aglx.png
    icon_xml_donator_xiaomao.png
    icon_xml_donator_xie.png)
  set(_raster_source "${CMAKE_CURRENT_SOURCE_DIR}/assets/${_raster_icon}")
  set(_raster_output "${_icon_output_dir}/${_raster_icon}")
  add_custom_command(
    OUTPUT "${_raster_output}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_icon_output_dir}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_raster_source}" "${_raster_output}"
    DEPENDS "${_raster_source}"
    COMMENT "Copying ${_raster_icon}"
    VERBATIM
  )
  list(APPEND _generated_icon_files "${_raster_output}")
endforeach()

# Generate the icon embedding blocks and the runtime manifest from the icon list.
set(_icon_asm "${_icon_output_dir}/icon_assets.inc")
set(_icon_manifest "${_icon_output_dir}/icon_manifest.inc")
set(_asm_body "/* Generated by CMake from bootstrapper/assets — do not edit. */\n")
set(_manifest_body "/* Generated by CMake from bootstrapper/assets — do not edit. */\n")
foreach(_icon_file IN LISTS _generated_icon_files)
  get_filename_component(_icon_name "${_icon_file}" NAME_WE)
  string(APPEND _asm_body
    "\".global ${_icon_name}_start\\n\"\n"
    "\".type   ${_icon_name}_start, @object\\n\"\n"
    "\".align  16\\n\"\n"
    "\"${_icon_name}_start:\\n\"\n"
    "\".incbin \\\"\" MAXHEN_ICON_ASSET_DIR \"/${_icon_name}.png\\\"\\n\"\n"
    "\"${_icon_name}_end:\\n\"\n"
    "\".global ${_icon_name}_size\\n\"\n"
    "\".type   ${_icon_name}_size, @object\\n\"\n"
    "\".align  4\\n\"\n"
    "\"${_icon_name}_size:\\n\"\n"
    "\".int    ${_icon_name}_end - ${_icon_name}_start\\n\"\n")
  string(APPEND _manifest_body "MAX_ICON(${_icon_name})\n")
endforeach()
file(GENERATE OUTPUT "${_icon_asm}" CONTENT "${_asm_body}")
file(GENERATE OUTPUT "${_icon_manifest}" CONTENT "${_manifest_body}")

file(GLOB _bootstrapper_sources CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/source/*.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
  "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
)
# pt.c / elfldr.c live in libmax_elfldr (raise_privileges + inject primitives).
list(FILTER _bootstrapper_sources EXCLUDE REGEX ".*/(pt|elfldr)\\.c$")

add_executable(bootstrapper ${_bootstrapper_sources})
max_configure_executable(bootstrapper C_STANDARD 11 CXX_STANDARD 20 NO_STRIP)

set(_max_daemon_elf "${MAXHEN_OUT_BIN}/daemon.elf")
set(_max_util_elf "${MAXHEN_OUT_BIN}/util.elf")
set(_max_elfldr_elf "${MAXHEN_OUT_BIN}/max_elfldr.elf")
set(_max_shellui_elf "${MAXHEN_OUT_BIN}/shellui.elf")
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/source/daemon.c"
  PROPERTIES OBJECT_DEPENDS
    "${_max_daemon_elf};${_max_util_elf};${_max_elfldr_elf};${_max_shellui_elf};${CMAKE_CURRENT_SOURCE_DIR}/assets/maxhen_sicon.png;${CMAKE_CURRENT_SOURCE_DIR}/assets/hero_bg.png;${CMAKE_CURRENT_SOURCE_DIR}/assets/hero_bg_sunset.png;${CMAKE_CURRENT_SOURCE_DIR}/assets/hero_bg_aero.png;${CMAKE_CURRENT_SOURCE_DIR}/assets/hero_bg_aurora.png;${_generated_icon_files}"
)
target_compile_definitions(bootstrapper PRIVATE
  MAXHEN_DAEMON_ELF="${_max_daemon_elf}"
  MAXHEN_UTIL_ELF="${_max_util_elf}"
  MAXHEN_ELFLDR_ELF="${_max_elfldr_elf}"
  MAXHEN_SHELLUI_ELF="${_max_shellui_elf}"
  MAXHEN_ICON_ASSET_DIR="${_icon_output_dir}"
)
target_include_directories(bootstrapper PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${_icon_output_dir}"
)
target_link_libraries(bootstrapper PRIVATE
  max_proc
  max_platform
  max_settings
  max_payload
  max_conflict
  max_ready
  max_elfldr
  max_elfldr_remote
  kernel_sys
  SceNotification
  SceSystemService
)
add_custom_target(bootstrapper_assets
  DEPENDS ${_generated_icon_files} "${_icon_asm}" "${_icon_manifest}")
add_dependencies(bootstrapper bootstrapper_assets daemon util shellui max_elfldr_server)

# Copy unstripped bootstrapper.elf as test.elf before stripping debug info.
add_custom_command(TARGET bootstrapper POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:bootstrapper> "${MAXHEN_OUT_BIN}/test.elf"
  COMMENT "Copying bootstrapper.elf to test.elf"
)
max_strip_debug(bootstrapper)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Declare the compressed payload as a real build output for unpacker.
set(_bootstrapper_lzma "${MAXHEN_OUT_BIN}/bootstrapper.elf.lzma")
set(_bootstrapper_lzma_size "${MAXHEN_OUT_BIN}/bootstrapper.elf.lzma.size")
set(_bootstrapper_sha1 "${MAXHEN_OUT_BIN}/bootstrapper.elf.sha1")
add_custom_command(
  OUTPUT "${_bootstrapper_lzma}" "${_bootstrapper_lzma_size}" "${_bootstrapper_sha1}"
  COMMAND "${Python3_EXECUTABLE}" "${MAXHEN_ROOT}/scripts/pack_bootstrapper.py"
    --input "$<TARGET_FILE:bootstrapper>"
  DEPENDS bootstrapper "${MAXHEN_ROOT}/scripts/pack_bootstrapper.py"
  COMMENT "Packing bootstrapper (lzma + size + sha1 of uncompressed ELF)"
  VERBATIM
)
add_custom_target(bootstrapper_packed
  DEPENDS "${_bootstrapper_lzma}" "${_bootstrapper_lzma_size}" "${_bootstrapper_sha1}")
add_dependencies(bootstrapper_packed bootstrapper)
