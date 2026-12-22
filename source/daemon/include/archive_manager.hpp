/* Copyright (C) 2026 MaxHEN
 *
 * Multi-format archive extraction & compression (ZIP, 7Z, RAR, TAR, TAR.GZ)
 * with multi-part volume support, password-protected RAR, and split output.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace max::daemon::http {

/** Case-insensitive suffix check. */
bool ends_with_ci(const std::string &s, const char *suffix);

struct ArchiveProgress {
  std::function<void(uint64_t total_bytes, uint64_t total_items)> set_totals;
  std::function<void(uint64_t delta_bytes, uint64_t delta_items)> add_progress;
  std::function<void(const std::string &current_file)> set_current_file;
  std::function<bool()> is_cancelled;
};

/** Flatten-extract files matching any extension in `exts` from a ZIP into `dest_dir`. */
bool extract_zip_flat_by_ext(
    const std::string &zip_path, const std::string &dest_dir,
    const std::vector<const char *> &exts, int &out_files, std::string &err,
    const std::function<void(int pct, int extracted)> &on_progress = {});

struct ArchiveExtractRequest {
  std::string archive_path;
  std::string dest_dir;
  std::string password;
  bool delete_after = false;
};

struct ArchiveCompressRequest {
  std::string src_path;
  std::string dest_path;
  uint64_t split_bytes = 0;
};

/** Returns true if path looks like a supported archive or first split part. */
bool is_supported_archive_path(const std::string &path);

/** Collects all sibling volume paths for a multi-part archive (or {path} for single). */
std::vector<std::string> collect_archive_volumes(const std::string &path);

/** Extract ZIP, 7Z, RAR (RAR4/RAR5 + password + multi-part), TAR, or TAR.GZ. */
bool extract_archive_any(const ArchiveExtractRequest &req, int &out_files,
                         std::string &err, const ArchiveProgress &progress = {});

/** Compress file/folder to ZIP, TAR, or TAR.GZ (with optional volume splitting). */
bool compress_archive_any(const ArchiveCompressRequest &req, std::string &err,
                          const ArchiveProgress &progress = {});

/** Stream USTAR+PAX TAR bundle of `paths` directly to `out_fd`. */
bool stream_tar_to_fd(const std::vector<std::string> &paths, int out_fd);

} // namespace max::daemon::http
