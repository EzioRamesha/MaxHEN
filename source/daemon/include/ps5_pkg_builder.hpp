/* Copyright (C) 2026 MaxHEN
 *
 * Streaming PS5 Debug / FPKG (\x7FFIH) package builder (ported from
 * itsmemac/Packwright Packwright.Pkg, GPL-3.0).
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace max::daemon::ps5_pkg {

struct Ps5PkgBuildOptions {
  std::string source_dir;
  std::string output_path;
  std::string content_id; // 36 chars (if empty, read from sce_sys/param.json)
  std::string title_override;
  std::string version_override;
  std::string passcode = "00000000000000000000000000000000"; // 32 chars
  bool auto_sign_elf = true;
  bool auto_keystone = true;
  bool deterministic_zero_seed = false; // for reproducible host tests
};

struct Ps5PkgBuildResult {
  bool ok = false;
  std::string output_path;
  std::string content_id;
  uint64_t package_size = 0;
  uint32_t inner_files = 0;
  uint32_t metadata_entries = 0;
  std::string error;
};

using Ps5PkgProgressCb =
    std::function<void(const std::string &stage, uint64_t done_bytes,
                       uint64_t total_bytes, const std::string &current_file)>;

Ps5PkgBuildResult build_ps5_fpkg(const Ps5PkgBuildOptions &opts,
                                 const Ps5PkgProgressCb &progress,
                                 std::atomic<bool> &cancel);

} // namespace max::daemon::ps5_pkg
