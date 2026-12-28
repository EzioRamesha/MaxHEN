/* Copyright (C) 2026 MaxHEN
 *
 * Micro-Overlay Backport Manager & Runtime unionfs Overlay implementation.
 */
#include "backport_overlay.hpp"

#include "atomic_fs.hpp"
#include "max_cjson.hpp"
#include "max_thread.hpp"
#include "pkg_meta_reader.hpp"
#include "ps5_backport_engine.hpp"
#include "ps5_image_reader.hpp"

#ifndef MAX_HOST_TEST
#include "daemon_power_state.hpp"
#include <max/log.h>
#include <sys/mount.h>
#include <sys/uio.h>
#endif

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>

#if !defined(MAX_HOST_TEST)
extern "C" int nmount(struct iovec *iov, unsigned int niov, int flags);
#endif

namespace max::daemon::backport_overlay {
namespace {

std::string to_lower_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c + 32);
  }
  return s;
}

bool ends_with_ci(const std::string &s, const char *sfx) {
  const size_t sl = std::strlen(sfx);
  if (s.size() < sl)
    return false;
  return to_lower_ascii(s.substr(s.size() - sl)) == sfx;
}

bool is_valid_tid(const std::string &tid) {
  if (tid.size() != 9)
    return false;
  if (tid.rfind("PPSA", 0) != 0 && tid.rfind("CUSA", 0) != 0)
    return false;
  for (size_t i = 4; i < 9; ++i) {
    if (tid[i] < '0' || tid[i] > '9')
      return false;
  }
  return true;
}

bool is_overlay_asset_rel(const std::string &rel_raw) {
  std::string rel = to_lower_ascii(rel_raw);
  while (!rel.empty() && rel.front() == '/')
    rel.erase(rel.begin());
  if (rel == "sce_sys/param.json" || rel == "eboot.bin")
    return true;
  if (rel.rfind("fakelib/", 0) == 0 || rel.rfind("fakelib2/", 0) == 0)
    return true;
  return ends_with_ci(rel, ".prx") || ends_with_ci(rel, ".sprx") ||
         ends_with_ci(rel, ".elf") || ends_with_ci(rel, ".self");
}

bool mkdir_p(const std::string &path) {
  if (path.empty())
    return false;
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    cur.push_back(path[i]);
    if ((path[i] == '/' && i > 0) || i + 1 == path.size()) {
      (void)::mkdir(cur.c_str(), 0777);
    }
  }
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool copy_file_exact(const std::string &src, const std::string &dst,
                     uint64_t &bytes_out) {
  const int in_fd = ::open(src.c_str(), O_RDONLY);
  if (in_fd < 0)
    return false;
  const size_t slash = dst.rfind('/');
  if (slash != std::string::npos)
    (void)mkdir_p(dst.substr(0, slash));
  const int out_fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out_fd < 0) {
    ::close(in_fd);
    return false;
  }
  char buf[65536];
  bytes_out = 0;
  for (;;) {
    const ssize_t n = ::read(in_fd, buf, sizeof(buf));
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ::close(in_fd);
      ::close(out_fd);
      return false;
    }
    size_t off = 0;
    while (off < static_cast<size_t>(n)) {
      const ssize_t w = ::write(out_fd, buf + off, static_cast<size_t>(n) - off);
      if (w <= 0) {
        ::close(in_fd);
        ::close(out_fd);
        return false;
      }
      off += static_cast<size_t>(w);
    }
    bytes_out += static_cast<uint64_t>(n);
  }
  ::close(in_fd);
  ::close(out_fd);
  return true;
}

void copy_overlay_dir_recursive(const std::string &src_dir,
                                const std::string &dst_dir,
                                const std::string &rel_prefix, int depth,
                                uint64_t &total_bytes) {
  if (depth > 4)
    return;
  DIR *d = ::opendir(src_dir.c_str());
  if (!d)
    return;
  while (struct dirent *ent = ::readdir(d)) {
    if (ent->d_name[0] == '.')
      continue;
    const std::string sfull = src_dir + "/" + ent->d_name;
    const std::string rel =
        rel_prefix.empty() ? std::string(ent->d_name)
                           : (rel_prefix + "/" + ent->d_name);
    struct stat st {};
    if (::stat(sfull.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      copy_overlay_dir_recursive(sfull, dst_dir, rel, depth + 1, total_bytes);
    } else if (S_ISREG(st.st_mode) && is_overlay_asset_rel(rel)) {
      uint64_t n = 0;
      if (copy_file_exact(sfull, dst_dir + "/" + rel, n))
        total_bytes += n;
    }
  }
  ::closedir(d);
}

void remove_dir_recursive(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return;
  while (struct dirent *ent = ::readdir(d)) {
    if (std::strcmp(ent->d_name, ".") == 0 ||
        std::strcmp(ent->d_name, "..") == 0)
      continue;
    const std::string full = dir + "/" + ent->d_name;
    struct stat st {};
    if (::lstat(full.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode))
      remove_dir_recursive(full);
    else
      (void)::unlink(full.c_str());
  }
  ::closedir(d);
  (void)::rmdir(dir.c_str());
}

bool read_text_file(const std::string &path, std::string &out) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 1024 * 1024) {
    ::close(fd);
    return false;
  }
  out.resize(static_cast<size_t>(st.st_size));
  const ssize_t n = ::read(fd, out.data(), out.size());
  ::close(fd);
  if (n != static_cast<ssize_t>(out.size())) {
    out.clear();
    return false;
  }
  return true;
}

bool write_overlay_meta(const std::string &dir, const OverlayEntry &e) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return false;
  cJSON_AddStringToObject(root, "title_id", e.title_id.c_str());
  cJSON_AddStringToObject(root, "target_fw", e.target_fw.c_str());
  cJSON_AddStringToObject(root, "source_path", e.source_path.c_str());
  cJSON_AddBoolToObject(root, "enabled", e.enabled);
  cJSON_AddBoolToObject(root, "has_fakelib", e.has_fakelib);
  cJSON_AddNumberToObject(root, "binaries_patched",
                          static_cast<double>(e.binaries_patched));
  cJSON_AddNumberToObject(root, "total_bytes",
                          static_cast<double>(e.total_bytes));
  char *s = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!s)
    return false;
  const bool ok =
      atomic_write_file(dir + "/.overlay.json", s, std::strlen(s));
  std::free(s);
  return ok;
}

bool read_overlay_meta(const std::string &dir, OverlayEntry &e) {
  std::string raw;
  if (!read_text_file(dir + "/.overlay.json", raw))
    return false;
  cJSON *root = cJSON_Parse(raw.c_str());
  if (!root || !cJSON_IsObject(root)) {
    if (root)
      cJSON_Delete(root);
    return false;
  }
  if (const char *v = max_cjson::string_item(root, "title_id"))
    e.title_id = v;
  if (const char *v = max_cjson::string_item(root, "target_fw"))
    e.target_fw = v;
  if (const char *v = max_cjson::string_item(root, "source_path"))
    e.source_path = v;
  if (cJSON *b = cJSON_GetObjectItemCaseSensitive(root, "enabled");
      b && cJSON_IsBool(b))
    e.enabled = cJSON_IsTrue(b);
  if (cJSON *b = cJSON_GetObjectItemCaseSensitive(root, "has_fakelib");
      b && cJSON_IsBool(b))
    e.has_fakelib = cJSON_IsTrue(b);
  if (cJSON *n = cJSON_GetObjectItemCaseSensitive(root, "binaries_patched");
      n && cJSON_IsNumber(n))
    e.binaries_patched = static_cast<uint32_t>(n->valuedouble);
  if (cJSON *n = cJSON_GetObjectItemCaseSensitive(root, "total_bytes");
      n && cJSON_IsNumber(n))
    e.total_bytes = static_cast<uint64_t>(n->valuedouble);
  cJSON_Delete(root);
  return is_valid_tid(e.title_id);
}

std::string extract_tid_from_param_json(const std::string &raw) {
  std::string tid;
  if (cJSON *root = cJSON_Parse(raw.c_str())) {
    if (const char *t = max_cjson::string_item(root, "titleId"))
      tid = t;
    cJSON_Delete(root);
  }
  return tid;
}

#ifndef MAX_HOST_TEST
void remove_empty_dirs_recursive(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return;
  while (struct dirent *ent = ::readdir(d)) {
    if (std::strcmp(ent->d_name, ".") == 0 ||
        std::strcmp(ent->d_name, "..") == 0)
      continue;
    const std::string full = dir + "/" + ent->d_name;
    struct stat st {};
    if (::lstat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
      remove_empty_dirs_recursive(full);
  }
  ::closedir(d);
  (void)::rmdir(dir.c_str());
}

struct ActiveMount {
  std::string title_id;
  std::string mountpoint;
  std::string sandbox_dir;
};

constexpr uint64_t kExitMountSuppressMs = 8000;

std::mutex g_mu;
std::vector<ActiveMount> g_active_mounts;
std::unordered_map<std::string, uint64_t> g_exiting_until_ms;
std::atomic<bool> g_running{false};
pthread_t g_thread{};
bool g_thread_started = false;

uint64_t mono_ms_now() noexcept {
  struct timespec ts {};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return static_cast<uint64_t>(ts.tv_sec) * 1000ull +
         static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

bool unionfs_mount(const char *from_dir, const char *fspath) noexcept {
  struct iovec iov[6]{};
  auto set_iov = [&](int idx, const char *s) {
    iov[idx].iov_base = const_cast<char *>(s);
    iov[idx].iov_len = std::strlen(s) + 1;
  };
  set_iov(0, "fstype");
  set_iov(1, "unionfs");
  set_iov(2, "from");
  set_iov(3, from_dir);
  set_iov(4, "fspath");
  set_iov(5, fspath);
  if (nmount(iov, 6, 0) == 0)
    return true;
  LOG_WARN("[backport-overlay] unionfs mount %s -> %s failed errno=%d (%s)",
           from_dir, fspath, errno, std::strerror(errno));
  return false;
}

bool is_mounted_already(const std::string &mp) {
  for (const auto &m : g_active_mounts) {
    if (m.mountpoint == mp)
      return true;
  }
  return false;
}

std::string find_highest_sandbox_dir(const std::string &tid) {
  std::string highest;
  int best_slot = -1;
  DIR *d = ::opendir("/mnt/sandbox");
  if (!d)
    return highest;
  const std::string prefix = tid + "_";
  while (struct dirent *ent = ::readdir(d)) {
    const char *name = ent->d_name;
    if (std::strncmp(name, prefix.c_str(), prefix.size()) != 0)
      continue;
    const char *num = name + prefix.size();
    if (!num[0])
      continue;
    bool digits_only = true;
    for (const char *p = num; *p; ++p) {
      if (*p < '0' || *p > '9') {
        digits_only = false;
        break;
      }
    }
    if (!digits_only)
      continue;
    const int slot = std::atoi(num);
    const std::string cand = std::string("/mnt/sandbox/") + name;
    struct stat st {};
    if (slot > best_slot && ::stat(cand.c_str(), &st) == 0 &&
        S_ISDIR(st.st_mode)) {
      best_slot = slot;
      highest = cand;
    }
  }
  ::closedir(d);
  return highest;
}

bool dir_has_sprx(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return false;
  bool found = false;
  while (struct dirent *ent = ::readdir(d)) {
    if (ent->d_name[0] == '.')
      continue;
    if (ends_with_ci(ent->d_name, ".sprx") ||
        ends_with_ci(ent->d_name, ".prx")) {
      found = true;
      break;
    }
  }
  ::closedir(d);
  return found;
}

void try_mount_overlay_for_tid(const std::string &tid) noexcept {
  if (!is_valid_tid(tid) || !g_running.load(std::memory_order_acquire) ||
      daemon_power_state_is_sleeping())
    return;
  const std::string ov_dir = std::string(kOverlaysRoot) + "/" + tid;
  OverlayEntry meta{};
  const bool has_overlay = read_overlay_meta(ov_dir, meta) && meta.enabled;

  std::lock_guard<std::mutex> lock(g_mu);
  const auto exit_it = g_exiting_until_ms.find(tid);
  if (exit_it != g_exiting_until_ms.end()) {
    if (mono_ms_now() < exit_it->second)
      return;
    g_exiting_until_ms.erase(exit_it);
  }
  // Wait until <sandbox>/<rnd>/common/lib exists before mounting pfsmnt so we
  // don't race SceSysCore while it is still creating -app0 -> -app0-patch0-union.
  const std::string sdir = find_highest_sandbox_dir(tid);
  if (sdir.empty())
    return;

  std::string clib;
  if (DIR *d = ::opendir(sdir.c_str())) {
    while (struct dirent *ent = ::readdir(d)) {
      if (ent->d_name[0] == '.')
        continue;
      const std::string cand = sdir + "/" + ent->d_name + "/common/lib";
      struct stat cst {};
      if (::stat(cand.c_str(), &cst) == 0 && S_ISDIR(cst.st_mode)) {
        clib = cand;
        break;
      }
    }
    ::closedir(d);
  }
  if (clib.empty())
    return;

  // 1. Mount micro-overlay over pfsmnt/<TID>-app0-patch0-union (or -app0)
  if (has_overlay) {
    for (const char *sfx : {"-app0-patch0-union", "-app0-union", "-app0"}) {
      const std::string target = std::string("/mnt/sandbox/pfsmnt/") + tid + sfx;
      struct stat st {};
      if (::stat(target.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        if (!is_mounted_already(target) &&
            unionfs_mount(ov_dir.c_str(), target.c_str())) {
          g_active_mounts.push_back({tid, target, ""});
          LOG_INFO("[backport-overlay] Mounted %s -> %s", ov_dir.c_str(),
                   target.c_str());
        }
        break;
      }
    }
  }

  // 2. BackPork-style fakelib mount: highest /mnt/sandbox/<TID>_NNN/<rnd>/common/lib

  std::string fl_dir;
  struct stat fl_st {};
  if (has_overlay && ::stat((ov_dir + "/fakelib").c_str(), &fl_st) == 0 &&
      S_ISDIR(fl_st.st_mode) && dir_has_sprx(ov_dir + "/fakelib")) {
    fl_dir = ov_dir + "/fakelib";
  } else if (has_overlay &&
             ::stat((ov_dir + "/fakelib2").c_str(), &fl_st) == 0 &&
             S_ISDIR(fl_st.st_mode) && dir_has_sprx(ov_dir + "/fakelib2")) {
    fl_dir = ov_dir + "/fakelib2";
  } else if (::stat((sdir + "/app0/fakelib").c_str(), &fl_st) == 0 &&
             S_ISDIR(fl_st.st_mode) && dir_has_sprx(sdir + "/app0/fakelib")) {
    fl_dir = sdir + "/app0/fakelib";
  } else if (::stat((sdir + "/app0/fakelib2").c_str(), &fl_st) == 0 &&
             S_ISDIR(fl_st.st_mode) && dir_has_sprx(sdir + "/app0/fakelib2")) {
    fl_dir = sdir + "/app0/fakelib2";
  } else if (has_overlay &&
             ::stat("/data/MaxHEN/fakelib", &fl_st) == 0 &&
             S_ISDIR(fl_st.st_mode) && dir_has_sprx("/data/MaxHEN/fakelib")) {
    fl_dir = "/data/MaxHEN/fakelib";
  }
  if (fl_dir.empty())
    return;

  if (!is_mounted_already(clib) && unionfs_mount(fl_dir.c_str(), clib.c_str())) {
    g_active_mounts.push_back({tid, clib, sdir});
    LOG_INFO("[backport-overlay] Mounted fakelib %s -> %s", fl_dir.c_str(),
             clib.c_str());
  }
}

void unmount_for_tid(const std::string &tid) noexcept {
  std::vector<ActiveMount> to_clean;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    for (size_t i = 0; i < g_active_mounts.size();) {
      if (tid.empty() || g_active_mounts[i].title_id == tid) {
        to_clean.push_back(std::move(g_active_mounts[i]));
        g_active_mounts.erase(g_active_mounts.begin() +
                              static_cast<ptrdiff_t>(i));
      } else {
        ++i;
      }
    }
  }
  // Unmount in reverse order (sandbox common/lib before pfsmnt) immediately so
  // SceSysCore's ppr_pfs_unmount() never blocks on a pinned unionfs mount.
  for (auto it = to_clean.rbegin(); it != to_clean.rend(); ++it) {
    const auto &m = *it;
    if (::unmount(m.mountpoint.c_str(), 0) == 0 ||
        ::unmount(m.mountpoint.c_str(), MNT_FORCE) == 0) {
      LOG_INFO("[backport-overlay] Unmounted %s", m.mountpoint.c_str());
    } else if (errno != ENOENT && errno != EINVAL) {
      LOG_WARN("[backport-overlay] Unmount %s failed errno=%d (%s)",
               m.mountpoint.c_str(), errno, std::strerror(errno));
    }
    if (!m.sandbox_dir.empty())
      remove_empty_dirs_recursive(m.sandbox_dir);
  }
}

void *overlay_worker(void *) {
  std::vector<OverlayEntry> cached_overlays;
  uint64_t last_refresh_ms = 0;
  while (g_running.load(std::memory_order_acquire)) {
    if (daemon_power_state_is_sleeping()) {
      ::usleep(500 * 1000);
      continue;
    }

    // Reap mounts whose sandbox app0 vanished (e.g. failed processSpawn before
    // BigAppStarted/BigAppExited ever fired).
    std::vector<std::string> stale_tids;
    {
      std::lock_guard<std::mutex> lock(g_mu);
      for (const auto &m : g_active_mounts) {
        if (!m.sandbox_dir.empty()) {
          struct stat st {};
          if (::stat((m.sandbox_dir + "/app0").c_str(), &st) != 0)
            stale_tids.push_back(m.title_id);
        }
      }
    }
    for (const auto &tid : stale_tids)
      notify_app_exited(tid);

    const uint64_t now = mono_ms_now();
    if (last_refresh_ms == 0 || now < last_refresh_ms ||
        (now - last_refresh_ms) >= 250) {
      cached_overlays = list_backport_overlays();
      last_refresh_ms = now;
    }

    bool any_enabled = false;
    for (const auto &ov : cached_overlays) {
      if (!g_running.load(std::memory_order_acquire))
        break;
      if (ov.enabled) {
        any_enabled = true;
        try_mount_overlay_for_tid(ov.title_id);
      }
    }
    ::usleep(any_enabled ? (5 * 1000) : (100 * 1000));
  }
  return nullptr;
}
#endif

} // namespace

OverlayCreateResult create_backport_overlay(const OverlayCreateOptions &opts) {
  OverlayCreateResult res{};
  struct stat st {};
  if (::stat(opts.source_path.c_str(), &st) != 0) {
    res.error = "Source path not found";
    return res;
  }

  std::string tid = opts.title_id;
  if (!tid.empty() && !is_valid_tid(tid)) {
    res.error = "Invalid Title ID";
    return res;
  }

  static std::atomic<uint64_t> g_stage_seq{0};
  const uint64_t seq = g_stage_seq.fetch_add(1, std::memory_order_relaxed);
  std::string temp_stage =
      std::string(kOverlaysRoot) + "/.staging_" +
      std::to_string(static_cast<long>(::getpid())) + "_" +
      std::to_string(seq);
  remove_dir_recursive(temp_stage);
  if (!mkdir_p(temp_stage)) {
    res.error = "Failed creating staging directory";
    return res;
  }

  uint64_t total_bytes = 0;
  if (S_ISDIR(st.st_mode)) {
    if (tid.empty()) {
      std::string pj;
      if (read_text_file(opts.source_path + "/sce_sys/param.json", pj))
        tid = extract_tid_from_param_json(pj);
    }
    copy_overlay_dir_recursive(opts.source_path, temp_stage, "", 0, total_bytes);
  } else {
    std::string img_err;
    auto sess = max::daemon::ps5_pkg::open_ps5_image_session(opts.source_path,
                                                              img_err);
    if (!sess) {
      const std::string low_src = to_lower_ascii(opts.source_path);
      if (low_src.size() > 4 && low_src.compare(low_src.size() - 4, 4, ".pkg") == 0) {
        const auto pkg_info = max::daemon::inspect_pkg_container(opts.source_path);
        const std::string pkg_tid =
            !tid.empty() ? tid : (pkg_info.valid ? pkg_info.title_id : std::string());
        if (is_valid_tid(pkg_tid)) {
          auto cap = capture_mounted_backport_overlay(pkg_tid, opts.target_fw,
                                                      opts.host_fw_ver);
          if (cap.ok) {
            remove_dir_recursive(temp_stage);
            return cap;
          }
          remove_dir_recursive(temp_stage);
          res.error = "Encrypted/retail .pkg (" + pkg_tid +
                      ") cannot be decrypted offline — launch the game first to capture from sandbox, or use an FPKG / extracted folder";
          return res;
        }
      }
      remove_dir_recursive(temp_stage);
      res.error = img_err.empty() ? "Unsupported image/file format" : img_err;
      return res;
    }
    for (const auto &en : sess->entries()) {
      if (en.is_dir || !is_overlay_asset_rel(en.rel_path) ||
          en.size > 256ULL * 1024 * 1024) {
        continue;
      }
      std::vector<uint8_t> buf(static_cast<size_t>(en.size));
      if (en.size > 0 && (!en.read_at || !en.read_at(0, buf.data(), buf.size())))
        continue;
      if (tid.empty() && to_lower_ascii(en.rel_path) == "sce_sys/param.json") {
        std::string pj(reinterpret_cast<const char *>(buf.data()), buf.size());
        tid = extract_tid_from_param_json(pj);
      }
      const std::string outp = temp_stage + "/" + en.rel_path;
      const size_t sl = outp.rfind('/');
      if (sl != std::string::npos)
        (void)mkdir_p(outp.substr(0, sl));
      if (atomic_write_file(outp, buf.data(), buf.size()))
        total_bytes += buf.size();
    }
  }

  if (!is_valid_tid(tid)) {
    remove_dir_recursive(temp_stage);
    res.error = "Could not detect Title ID (provide TID or sce_sys/param.json)";
    return res;
  }

  const std::string final_dir = std::string(kOverlaysRoot) + "/" + tid;
  remove_dir_recursive(final_dir);
  if (::rename(temp_stage.c_str(), final_dir.c_str()) != 0) {
    remove_dir_recursive(temp_stage);
    res.error = "Failed moving overlay into place";
    return res;
  }

  max::daemon::backport::BackportRunOptions bp_opts{};
  bp_opts.game_dir = final_dir;
  bp_opts.target_fw = opts.target_fw.empty() ? "auto" : opts.target_fw;
  bp_opts.host_fw_ver = opts.host_fw_ver;
  bp_opts.create_backups = false;
  bp_opts.patch_param_json = true;
  const auto bp_res = max::daemon::backport::backport_game_folder(bp_opts);
  if (!bp_res.ok) {
    res.error = bp_res.error;
    return res;
  }

  struct stat fl_st {};
  OverlayEntry entry{};
  entry.title_id = tid;
  entry.target_fw = bp_res.target_label;
  entry.source_path = opts.source_path;
  entry.enabled = true;
  entry.has_fakelib =
      (::stat((final_dir + "/fakelib").c_str(), &fl_st) == 0 &&
       S_ISDIR(fl_st.st_mode));
  entry.binaries_patched = bp_res.binaries_patched;
  entry.total_bytes = total_bytes;
  (void)write_overlay_meta(final_dir, entry);

  res.ok = true;
  res.entry = entry;
  return res;
}

OverlayCreateResult capture_mounted_backport_overlay(const std::string &title_id,
                                                   const std::string &target_fw,
                                                   uint32_t host_fw_ver) {
  OverlayCreateResult res{};
  if (!is_valid_tid(title_id)) {
    res.error = "Invalid Title ID";
    return res;
  }
  std::string mounted_dir;
  for (const char *sfx : {"-app0-patch0-union", "-app0-union", "-app0"}) {
    const std::string cand =
        std::string("/mnt/sandbox/pfsmnt/") + title_id + sfx;
    struct stat st {};
    if (::stat(cand.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      mounted_dir = cand;
      break;
    }
  }
  if (mounted_dir.empty()) {
    for (int slot = 999; slot >= 0; --slot) {
      char cand[128]{};
      std::snprintf(cand, sizeof(cand), "/mnt/sandbox/%s_%03d/app0",
                    title_id.c_str(), slot);
      struct stat st {};
      if (::stat(cand, &st) == 0 && S_ISDIR(st.st_mode)) {
        mounted_dir = cand;
        break;
      }
    }
  }
  if (mounted_dir.empty()) {
    res.error = "Game is not currently mounted in pfsmnt/sandbox; launch it first";
    return res;
  }
  OverlayCreateOptions opts{};
  opts.source_path = mounted_dir;
  opts.title_id = title_id;
  opts.target_fw = target_fw.empty() ? "auto" : target_fw;
  opts.host_fw_ver = host_fw_ver;
  return create_backport_overlay(opts);
}

std::vector<OverlayEntry> list_backport_overlays() {
  std::vector<OverlayEntry> out;
  DIR *d = ::opendir(kOverlaysRoot);
  if (!d)
    return out;
  while (struct dirent *ent = ::readdir(d)) {
    if (ent->d_name[0] == '.')
      continue;
    OverlayEntry e{};
    if (read_overlay_meta(std::string(kOverlaysRoot) + "/" + ent->d_name, e))
      out.push_back(std::move(e));
  }
  ::closedir(d);
  return out;
}

bool set_backport_overlay_enabled(const std::string &title_id, bool enabled) {
  if (!is_valid_tid(title_id))
    return false;
  const std::string dir = std::string(kOverlaysRoot) + "/" + title_id;
  OverlayEntry e{};
  if (!read_overlay_meta(dir, e))
    return false;
  e.enabled = enabled;
  if (!write_overlay_meta(dir, e))
    return false;
#ifndef MAX_HOST_TEST
  if (!enabled)
    unmount_for_tid(title_id);
#endif
  return true;
}

bool delete_backport_overlay(const std::string &title_id) {
  if (!is_valid_tid(title_id))
    return false;
#ifndef MAX_HOST_TEST
  unmount_for_tid(title_id);
#endif
  remove_dir_recursive(std::string(kOverlaysRoot) + "/" + title_id);
  return true;
}

bool start() noexcept {
#ifdef MAX_HOST_TEST
  return true;
#else
  std::lock_guard<std::mutex> lock(g_mu);
  if (g_running.load(std::memory_order_acquire))
    return true;
  g_running.store(true, std::memory_order_release);
  if (max::daemon::pthread_create_with_stack(&g_thread, overlay_worker,
                                             nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    return false;
  }
  g_thread_started = true;
  return true;
#endif
}

void stop() noexcept {
#ifndef MAX_HOST_TEST
  pthread_t th{};
  bool join = false;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_running.store(false, std::memory_order_release);
    if (g_thread_started) {
      th = g_thread;
      g_thread_started = false;
      join = true;
    }
  }
  if (join)
    (void)pthread_join(th, nullptr);
  unmount_for_tid("");
#endif
}

void notify_app_launching(const std::string &title_id) noexcept {
#ifdef MAX_HOST_TEST
  (void)title_id;
#else
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_exiting_until_ms.erase(title_id);
  }
  try_mount_overlay_for_tid(title_id);
#endif
}

void notify_app_exited(const std::string &title_id) noexcept {
#ifdef MAX_HOST_TEST
  (void)title_id;
#else
  if (!title_id.empty()) {
    std::lock_guard<std::mutex> lock(g_mu);
    g_exiting_until_ms[title_id] = mono_ms_now() + kExitMountSuppressMs;
  }
  unmount_for_tid(title_id);
#endif
}

} // namespace max::daemon::backport_overlay
