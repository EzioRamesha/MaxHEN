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
  std::string category_override;    // "", "gd" (Base), "gp" (Patch), "ac" (DLC)
  std::string target_content_id;    // optional targetContentId for Patch (gp)
  std::string required_fw_override; // e.g. "04.00" or "0x04000000"
  std::string backport_fw;          // e.g. "11.40", "7.61", "auto"
  std::string archive_password;
  std::string stage_dir = "/data/MaxHEN/tmp_pkg_build";
  std::string passcode = "00000000000000000000000000000000"; // 32 chars
  bool auto_sign_elf = true;
  bool auto_keystone = true;
  bool deterministic_zero_seed = false; // for reproducible host tests
};

struct Ps5BuildInspectResult {
  bool ok = false;
  std::string format; // empty for folder, else exfat/ffpfsc/ufs2/archive
  std::string title;
  std::string title_id;
  std::string content_id;
  std::string version;
  std::string sdk_version;
  std::string required_fw;
  std::string recommended_stage_dir;
  std::string eboot_status; // fself, raw_elf, missing, other, image, archive
  bool has_icon = false;
  bool has_keystone = false;
  bool has_dds = false;
  uint64_t bytes = 0;
  uint64_t files = 0;
  uint64_t out_free_bytes = 0;
  uint64_t temp_free_bytes = 0;
  bool out_space_ok = true;
  bool temp_space_ok = true;
  std::string error;
};

struct Ps5PkgBuildResult {
  bool ok = false;
  std::string output_path;
  std::string content_id;
  uint64_t package_size = 0;
  uint32_t inner_files = 0;
  uint32_t metadata_entries = 0;
  bool verified = false;
  std::string verify_summary;
  std::string error;
};

using Ps5PkgProgressCb =
    std::function<void(const std::string &stage, uint64_t done_bytes,
                       uint64_t total_bytes, const std::string &current_file)>;

using Ps5ArchiveExtractFn =
    std::function<bool(const std::string &archive_path,
                       const std::string &dest_dir,
                       const std::string &password, std::string &err)>;

std::string select_cross_drive_stage_dir(
    const std::string &src_path, const std::string &out_path,
    const std::string &requested_stage_dir = "", uint64_t required_bytes = 0);

Ps5BuildInspectResult inspect_ps5_build_source(
    const std::string &src_path, const std::string &out_path = "",
    const std::string &stage_root = "/data/MaxHEN");

Ps5PkgBuildResult build_ps5_fpkg(const Ps5PkgBuildOptions &opts,
                                 const Ps5PkgProgressCb &progress,
                                 std::atomic<bool> &cancel);

Ps5PkgBuildResult build_ps5_fpkg_from_source(
    const Ps5PkgBuildOptions &opts, const Ps5ArchiveExtractFn &extract_archive,
    const Ps5PkgProgressCb &progress, std::atomic<bool> &cancel);

bool verify_ps5_pkg_file(const std::string &pkg_path, std::string &summary_out);

bool extract_ps5_pkg_metadata(const std::string &pkg_path,
                              const std::string &dest_dir,
                              uint32_t &extracted_out,
                              std::string &err_out);

} // namespace max::daemon::ps5_pkg
