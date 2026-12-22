/* Copyright (C) 2026 MaxHEN
 *
 * Crit daemon IPC routes: filesystem queries, copies, permissions, and remount.
 * Path normalization and root-safety validation run before any OS syscall.
 */
#include "daemon_ipc_routes.hpp"

#include "daemon_ops.hpp"
#include "max_cjson.hpp"
#include "daemon_pkg_installer.hpp"
#include "browser_fullscreen.hpp"

#include <max/ipc_validation.hpp>
#include <max/platform.h>

#include <cerrno>
#include <cstring>
#include <string>
#include <sys/mount.h>
#include <sys/stat.h>

bool copy_recursive(const char *source, const char *destination);
bool copy_file(const char *source, const char *destination);
uint64_t calculate_total_size(const char *path);
extern "C" int unmount(const char *path, int flags);

namespace max::daemon::ipc_routes {
namespace {

using max::ipc::PayloadKind;
using max::ipc::Reply;
using max::ipc::RequestContext;
using max::ipc::RouteEntry;

Reply handle_remount_folder(const RequestContext &ctx) {
  const std::string dest =
      max_cjson::string_item(ctx.json, "mount_dest", "");
  const std::string src = max_cjson::string_item(ctx.json, "mount_src", "");
  LOG_DEBUG("remount source selected: %s -> %s", src.c_str(), dest.c_str());

  if (!max::ipc::validate_remount_paths(src, dest)) {
    max_notify(true, "notify.ipc.invalid_path", dest.length());
    return Reply::invalid("invalid remount path");
  }

  mkdir(dest.c_str(), 0777);

  const std::string json_path = dest + "/sce_sys/param.json";
  if (if_exists(json_path.c_str())) {
    LOG_DEBUG("param.json exists, trying to unmount");
    int retries = 0;
    while (unmount(dest.c_str(), 0) < 0) {
      if (retries == 0) {
        LOG_DEBUG("unmounting before remount");
      } else {
        LOG_ERROR("retrying attempt unmounting %d | prev. error %s", retries,
                  strerror(errno));
      }
      if (errno != EBUSY || retries >= 15) {
        max_notify(true, "notify.fs.unmount", strerror(errno));
        return Reply::failed("unmount retry limit exceeded");
      }
      ++retries;
      usleep(100000);
    }
  }

  if (!remount(src.c_str(), dest.c_str(), 0)) {
    if (errno == EBADF || errno == EPERM || errno == EIO) {
      LOG_DEBUG("remount failed, trying to unmount first");
      unmount(dest.c_str(), 0);
    }
    if (!remount(src.c_str(), dest.c_str(), MNT_UPDATE)) {
      max_notify(true, "notify.fs.remount", strerror(errno), src.c_str());
      LOG_ERROR("remount error: %s Path: %s", strerror(errno), src.c_str());
      return Reply::failed("remount failed");
    }
  }

  return Reply::ok();
}

Reply handle_stat_cmd(const RequestContext &ctx) {
  const char *path = max_cjson::string_item(ctx.json, "path");
  if (!path || !max::ipc::is_safe_abs_path(path)) {
    LOG_ERROR("BREW_STAT_CMD: missing or unsafe path");
    return Reply::invalid("invalid path");
  }

  struct stat st {};
  if (stat(path, &st) != 0) {
    LOG_ERROR("error for %s | %s", path, strerror(errno));
    return Reply::failed("stat failed");
  }

  const std::string size_str = std::to_string(static_cast<long long>(st.st_size));
  LOG_DEBUG("%s exists | size %s", path, size_str.c_str());
  return Reply::ok(size_str);
}

Reply handle_calc_dir_size(const RequestContext &ctx) {
  const char *path = max_cjson::string_item(ctx.json, "path");
  if (!path || !max::ipc::is_safe_abs_path(path)) {
    LOG_ERROR("BREW_CALC_DIR_SIZE: missing or unsafe path");
    return Reply::invalid("invalid path");
  }

  const uint64_t size = calculate_total_size(path);
  const std::string size_str = std::to_string(static_cast<unsigned long long>(size));
  LOG_DEBUG("calculated directory size %s", size_str.c_str());
  return Reply::ok(size_str);
}

Reply handle_copy_file(const RequestContext &ctx) {
  const char *src = max_cjson::string_item(ctx.json, "path");
  const char *dest = max_cjson::string_item(ctx.json, "dest");
  if (!src || !dest || !max::ipc::is_safe_abs_path(src) ||
      !max::ipc::is_safe_abs_path(dest)) {
    LOG_ERROR("BREW_COPY_FILE: missing or unsafe path/dest");
    return Reply::invalid("invalid path");
  }

  if (!copy_file(src, dest)) {
    LOG_ERROR("error for %s | %s", src, strerror(errno));
    return Reply::failed("copy_file failed");
  }
  return Reply::ok();
}

Reply handle_copy_dir(const RequestContext &ctx) {
  const char *src = max_cjson::string_item(ctx.json, "path");
  const char *dest = max_cjson::string_item(ctx.json, "dest");
  if (!src || !dest || !max::ipc::is_safe_abs_path(src) ||
      !max::ipc::is_safe_abs_path(dest)) {
    LOG_ERROR("BREW_COPY_DIR: missing or unsafe path/dest");
    return Reply::invalid("invalid path");
  }

  const uint64_t total = calculate_total_size(src);
  if (!copy_recursive(src, dest)) {
    LOG_ERROR("error for %s | %s", src, strerror(errno));
    return Reply::failed("copy_recursive failed");
  }
  return Reply::ok(std::to_string(static_cast<unsigned long long>(total)));
}

Reply handle_delete_dir(const RequestContext &ctx) {
  const char *path = max_cjson::string_item(ctx.json, "path");
  if (!path || !max::ipc::is_safe_mutable_tree_path(path)) {
    LOG_ERROR("BREW_DELETE_DIR: missing or protected path");
    return Reply::invalid("invalid or protected path");
  }

  return rmtree(path) ? Reply::ok() : Reply::failed("rmtree failed");
}

Reply handle_test_sb_file(const RequestContext &ctx) {
  const char *path = max_cjson::string_item(ctx.json, "path");
  if (!path || !max::ipc::is_safe_abs_path(path)) {
    LOG_ERROR("BREW_TEST_SB_FILE: missing or unsafe path");
    return Reply::invalid("invalid path");
  }
  return test_sb_file(path) ? Reply::ok() : Reply::failed("test_sb_file failed");
}

Reply handle_chmod_dir(const RequestContext &ctx) {
  LOG_DEBUG("BREW_CHMOD_DIR called");
  const char *path = max_cjson::string_item(ctx.json, "path");
  if (!path || !max::ipc::is_safe_mutable_tree_path(path)) {
    LOG_ERROR("BREW_CHMOD_DIR: missing or protected path");
    return Reply::invalid("invalid path");
  }
  change_permissions_recursive(path);
  return Reply::ok();
}

Reply handle_install_pkg(const RequestContext &ctx) {
  const char *path = max_cjson::string_item(ctx.json, "path");
  if (!path || !path[0]) {
    return Reply::invalid("invalid path");
  }
  const cJSON *force_item =
      ctx.json ? cJSON_GetObjectItemCaseSensitive(ctx.json, "force") : nullptr;
  PkgInstallRequest req{};
  req.path = path;
  req.force = force_item && cJSON_IsTrue(force_item);
  const PkgInstallResult res = max::daemon::install_pkg(req);
  switch (res.status) {
  case PkgInstallStatus::Started:
    return Reply::ok(res.title_id);
  case PkgInstallStatus::AlreadyInstalled:
    return Reply::failed("already_installed:" + res.title_id);
  case PkgInstallStatus::InvalidPath:
    return Reply::invalid(res.message);
  case PkgInstallStatus::NotFound:
  case PkgInstallStatus::BackendFailed:
    return Reply::failed(res.message);
  }
  return Reply::failed("install failed");
}

Reply handle_browser_fullscreen(const std::string &payload) {
  cJSON *root = cJSON_Parse(payload.c_str());
  std::string action = "apply";
  if (root) {
    if (const cJSON *a = cJSON_GetObjectItemCaseSensitive(root, "action");
        cJSON_IsString(a) && a->valuestring) {
      action = a->valuestring;
    }
    cJSON_Delete(root);
  }
  if (action != "apply" && action != "restore" && action != "status") {
    return Reply::failed("action must be apply, restore, or status");
  }
  if (action == "status") {
    const auto st = max::daemon::get_browser_fullscreen_status();
    return st.supported ? Reply::ok(st.applied ? "1" : "0")
                        : Reply::failed(st.message);
  }
  const bool restore = (action == "restore");
  const auto st = max::daemon::apply_browser_fullscreen(restore);
  if (st.supported && st.ok)
    return Reply::ok(st.message);
  return Reply::failed(st.message.empty() ? "browser fullscreen failed"
                                          : st.message);
}

constexpr RouteEntry kFsRoutes[] = {
    {BREW_REMOUNT_FOLDER, PayloadKind::Json, handle_remount_folder,
     "BREW_REMOUNT_FOLDER"},
    {BREW_STAT_CMD, PayloadKind::Json, handle_stat_cmd, "BREW_STAT_CMD"},
    {BREW_CALC_DIR_SIZE, PayloadKind::Json, handle_calc_dir_size,
     "BREW_CALC_DIR_SIZE"},
    {BREW_COPY_FILE, PayloadKind::Json, handle_copy_file, "BREW_COPY_FILE"},
    {BREW_COPY_DIR, PayloadKind::Json, handle_copy_dir, "BREW_COPY_DIR"},
    {BREW_DELETE_DIR, PayloadKind::Json, handle_delete_dir, "BREW_DELETE_DIR"},
    {BREW_TEST_SB_FILE, PayloadKind::Json, handle_test_sb_file,
     "BREW_TEST_SB_FILE"},
    {BREW_CHMOD_DIR, PayloadKind::Json, handle_chmod_dir, "BREW_CHMOD_DIR"},
    {BREW_INSTALL_PKG, PayloadKind::Json, handle_install_pkg,
     "BREW_INSTALL_PKG"},
    {BREW_BROWSER_FULLSCREEN, PayloadKind::Json, handle_browser_fullscreen,
     "BREW_BROWSER_FULLSCREEN"},
};

} // namespace

void register_fs_routes(max::ipc::CommandRouter &router) {
  (void)router.register_routes(kFsRoutes);
}

} // namespace max::daemon::ipc_routes
