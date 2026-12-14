/* Copyright (C) 2026 MaxHEN
 *
 * Deep SaveDataStore module.
 * Owns canonical PS4/PS5 save discovery across all four directories
 * (savedata_prospero, savedata_prospero_meta, savedata, savedata_meta),
 * directory fingerprinting, safe TAR archiving/extraction, Save Vault
 * sync/restore, and USB mirroring. Parameterized by home_root/vault_root
 * for local-substitutable host testing.
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon {

struct SaveEntry {
  std::string uid;
  std::string title_id;
  std::string subdir;
  std::string path;
  bool is_ps5 = false;
  uint64_t size_bytes = 0;
};

struct VaultSyncResult {
  int synced_profiles = 0;
  int restored_profiles = 0;
};

class SaveDataStore {
public:
  explicit SaveDataStore(std::string home_root = "/user/home",
                         std::string vault_root = "/data/MaxHEN/save_vault");

  std::vector<std::string> list_profiles() const;
  std::vector<SaveEntry> list_saves(const std::string &uid_filter = {}) const;
  std::string resolve_primary_save_dir(const std::string &uid,
                                       const std::string &title_id) const;

  VaultSyncResult sync_title_to_vault(const std::string &title_id,
                                      bool allow_restore,
                                      const std::string &usb_vault_root = {}) const;
  int sync_all_to_vault() const;
  int mirror_vault_to_usb(const std::string &usb_vault_root) const;

  static bool is_valid_title_id(const std::string &tid);
  static bool is_safe_token(const std::string &tok);
  static bool dir_has_files(const std::string &dir);
  static uint64_t dir_size_bytes(const std::string &dir);
  static uint64_t fingerprint(const std::string &dir_path);
  static bool copy_dir_recursive(const std::string &src,
                                 const std::string &dst);
  static bool archive_tar(const std::string &src_dir,
                          const std::string &tar_path);
  static bool extract_tar(const std::string &tar_path,
                          const std::string &dst_dir);
  static bool atomic_write_file(const std::string &path, const void *data,
                                size_t len);
  static void fsync_dir(const std::string &dir_path);

private:
  std::string home_root_;
  std::string vault_root_;
};

const SaveDataStore &default_save_store();

} // namespace max::daemon
