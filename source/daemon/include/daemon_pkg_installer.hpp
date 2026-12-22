/* Copyright (C) 2026 MaxHEN
 *
 * Deep daemon-owned PKG Installer module.
 * Owns path normalization, PKG/SFO header inspection, already-installed
 * base-game guards (allowing patches/DLC and explicit force reinstalls),
 * and platform backend fallback orchestration behind PkgInstallBackend.
 */
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace max::daemon {

enum class PkgInstallStatus {
  Started,
  AlreadyInstalled,
  InvalidPath,
  NotFound,
  BackendFailed,
};

struct PkgInstallRequest {
  std::string path;
  std::string content_id;
  uint64_t pkg_size = 0;
  bool force = false;
};

struct PkgHeaderInfo {
  std::string content_id;
  std::string title_id;
  uint64_t pkg_size = 0;
  bool is_patch_or_dlc = false;
  bool valid = false;
  bool truncated = false;
};

struct PkgInstallResult {
  PkgInstallStatus status = PkgInstallStatus::BackendFailed;
  std::string normalized_path;
  std::string title_id;
  std::string content_id;
  int task_id = -1;
  bool is_patch_or_dlc = false;
  std::string message;
};

/**
 * Seam separating PkgInstaller policy from platform install mechanics.
 * Satisfied by Ps5AppInstBgftAdapter, Ps4BgftAdapter, ShellUiFallbackAdapter,
 * and FakePkgInstallBackend in host tests.
 */
class PkgInstallBackend {
public:
  virtual ~PkgInstallBackend() = default;
  virtual bool install(const std::string &uri, const std::string &content_id,
                       uint64_t pkg_size) = 0;
  virtual bool install_ex(const PkgInstallRequest &req,
                          const PkgInstallResult &meta) {
    return install(meta.normalized_path, meta.content_id, req.pkg_size);
  }
};

class PkgInstaller {
public:
  PkgInstaller(PkgInstallBackend *primary,
               PkgInstallBackend *fallback = nullptr,
               std::vector<std::string> app_roots = {"/user/app",
                                                     "/mnt/ext0/user/app",
                                                     "/mnt/ext1/user/app"});

  PkgInstallResult install(const PkgInstallRequest &req) const;

  static bool is_http_uri(const std::string &uri);
  static bool is_safe_local_path(const std::string &path);
  static bool is_staged_pkg_path(const std::string &path);
  static std::string normalize_local_path(const std::string &path);
  static PkgHeaderInfo inspect_pkg_header(const std::string &path);
  bool is_title_installed(const std::string &title_id) const;
  bool is_filename_base_installed(std::string_view clean_name,
                                  std::string &installed_tid_out) const;

private:
  PkgInstallBackend *primary_ = nullptr;
  PkgInstallBackend *fallback_ = nullptr;
  std::vector<std::string> app_roots_;
};

PkgInstaller &default_pkg_installer();
PkgInstallResult install_pkg(const PkgInstallRequest &req);
bool install_app_title_dir(const std::string &dir_path, std::string &err_out);
void schedule_post_install_cleanup(const PkgInstallResult &res,
                                   bool delete_after);
std::string pkg_install_status_json();

} // namespace max::daemon
