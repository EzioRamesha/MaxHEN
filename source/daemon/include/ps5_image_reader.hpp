/* Copyright (C) 2026 MaxHEN
 *
 * Streaming read-only PS5 container image reader (.exfat, .ffpkg, .ffpfs,
 * .ffpfsc) for inspecting and unpacking game dumps into a folder for
 * build_ps5_fpkg().
 */
#pragma once

#include "pkg_meta_reader.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace max::daemon::ps5_pkg {

enum class Ps5ImageFormat {
  Unknown = 0,
  Exfat = 1,
  Pfs = 2,
  Ufs2 = 3,
};

const char *ps5_image_format_name(Ps5ImageFormat fmt);
Ps5ImageFormat detect_ps5_image_format(const std::string &path);

struct Ps5ImageInspectResult {
  bool ok = false;
  Ps5ImageFormat format = Ps5ImageFormat::Unknown;
  SfoMetadata meta{};
  bool has_icon = false;
  uint64_t image_size = 0;
  std::string error;
};

Ps5ImageInspectResult inspect_ps5_image(const std::string &path);
bool extract_ps5_image_icon_png(const std::string &path,
                                std::vector<uint8_t> &out_png);

using Ps5ImageProgressCb = std::function<void(
    const std::string &stage, uint64_t done_bytes, uint64_t total_bytes,
    const std::string &current_file)>;

bool extract_ps5_image_to_dir(const std::string &image_path,
                              const std::string &dest_dir,
                              const Ps5ImageProgressCb &progress,
                              std::atomic<bool> &cancel, std::string &err_out);

} // namespace max::daemon::ps5_pkg
