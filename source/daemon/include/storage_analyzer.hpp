#pragma once

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace storage_analyzer {

struct MountInfo {
  std::string path;
  uint64_t total_mb = 0;
  uint64_t free_mb = 0;
};

struct TreeEntry {
  std::string name;
  std::string path;
  bool is_dir = false;
  uint64_t bytes = 0;
  uint64_t files = 0;
  uint64_t dirs = 0;
};

struct TreeResult {
  bool ok = false;
  std::string root;
  uint64_t total_bytes = 0;
  uint64_t total_files = 0;
  uint64_t total_dirs = 0;
  std::vector<TreeEntry> children;
  std::string error;
};

struct GamePart {
  std::string category;  // "Game", "Update", "Add-ons", "Downloads", "Metadata", "Saves", "External Dump"
  std::string path;
  uint64_t bytes = 0;
  uint64_t files = 0;
};

struct GameStorageInfo {
  std::string title_id;
  std::string name;
  std::string icon_path;
  uint64_t total_bytes = 0;
  int64_t last_saved = 0;
  std::vector<GamePart> parts;
};

struct CleanupCandidate {
  std::string path;
  std::string category;  // "crash", "partial", "log", "pkg_installed", "update_residue", "orphan_dir", "pup", "temp", "pkg_external"
  std::string tier;      // "safe" | "review"
  std::string reason;
  std::string title_id;
  uint64_t bytes = 0;
  bool is_dir = false;
  bool protected_item = false;
};

struct CleanSelectedResult {
  bool ok = true;
  bool dry_run = true;
  int removed = 0;
  int skipped = 0;
  uint64_t freed_bytes = 0;
  std::vector<std::string> removed_paths;
  std::vector<std::string> skipped_paths;
};

/**
 * @brief Returns true if a directory contains only Sony update workspace residue files.
 * Ported from PS5-Cleanup (rest_ordner.h): delta.pkg, latest.pbm, latest.pbm.backup,
 * patch_disc.relocinfo, latest_deltasource.map (with no eboot.bin, app.pkg, or sce_sys).
 */
bool has_only_update_residue(const std::string &dir_path);

/**
 * @brief Parses a PS4/PS5 PKG header (\x7FCNT) to extract title ID and content kind.
 * Returns true if the header has valid CNT magic and a 9-char Title ID.
 */
bool parse_pkg_header(const std::string &pkg_path,
                      std::string &out_title_id,
                      char &out_kind);

/**
 * @brief Returns true if the Title ID is a known jailbreak entrypoint that must be protected.
 */
bool is_protected_jailbreak_title(const std::string &title_id);

/**
 * @brief Collects mounted storage capacities across /data, /user, /mnt/ext0..1, /mnt/usb0..7.
 */
std::vector<MountInfo> collect_mounts(const std::string &root_prefix = "");

/**
 * @brief Walks a directory on the same st_dev volume and returns immediate children sorted by bytes.
 * Never crosses mount boundaries or follows symlinks.
 */
TreeResult analyze_tree(const std::string &target_path,
                        size_t max_entries = 60,
                        const std::string &root_prefix = "");

/**
 * @brief Aggregates real disk usage per Title ID across app, patch, addcont, download, appmeta,
 * savedata, and external mount.lnk/mount_img.lnk targets.
 */
std::vector<GameStorageInfo> analyze_games(const std::string &root_prefix = "");

/**
 * @brief Scans storage for safe and review cleanup candidates with human-readable reasons.
 */
std::vector<CleanupCandidate> scan_cleanup(const std::string &root_prefix = "",
                                           std::time_t now_override = 0);

/**
 * @brief Safely deletes (or dry-run previews) user-selected cleanup paths.
 */
CleanSelectedResult clean_selected(const std::vector<std::string> &paths,
                                   bool dry_run,
                                   const std::string &root_prefix = "");

}  // namespace storage_analyzer
