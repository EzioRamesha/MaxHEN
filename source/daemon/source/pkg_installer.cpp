/* Copyright (C) 2026 MaxHEN
 *
 * Deep daemon-owned PKG Installer module + platform backend adapters.
 */
#include "daemon_pkg_installer.hpp"

#ifndef MAX_HOST_TEST
#include "plugin_ui_bridge_server.hpp"
#include <max/log.h>
#include <max/ucred.h>
#endif

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
#include <ps5/kernel.h>
#include <sys/mman.h>
extern "C" int sceKernelLoadStartModule(const char *name, size_t argc,
                                        const void *argv, uint32_t flags,
                                        uint32_t opt, int *result);
extern "C" int sceUserServiceGetForegroundUser(int *userId);
#elif !defined(MAX_HOST_TEST) && (defined(__ORBIS__) || defined(PS4))
extern "C" bool max_ps4_bgft_install_pkg(const char *pkg_path);
#endif

namespace max::daemon {

namespace {

bool is_valid_title_id(const std::string &tid) {
  if (tid.size() != 9)
    return false;
  for (size_t i = 0; i < 4; ++i) {
    if (!std::isupper(static_cast<unsigned char>(tid[i])))
      return false;
  }
  for (size_t i = 4; i < 9; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(tid[i])))
      return false;
  }
  return true;
}

bool file_exists(const std::string &path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool dir_exists(const std::string &path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)

bool daemon_ps5_bgft_install(const std::string &uri, const std::string &disp,
                             const std::string &content_id, uint64_t pkg_size,
                             bool is_http) {
  struct BgftParam {
    int user_id;
    int entitlement_type;
    const char *id;
    const char *content_url;
    const char *content_ex_url;
    const char *content_name;
    const char *icon_path;
    const char *sku_id;
    uint32_t option;
    const char *playgo_scenario_id;
    const char *release_date;
    const char *package_type;
    const char *package_sub_type;
    uint64_t package_size;
  };
  struct BgftParamEx {
    BgftParam param;
    uint64_t slot;
  };
  static_assert(sizeof(BgftParam) == 104, "BGFT param ABI mismatch");
  static_assert(sizeof(BgftParamEx) == 112, "BGFT param_ex ABI mismatch");
  struct BgftHeap {
    void *heap;
    size_t size;
  };
  static std::mutex s_bgft_mu;
  static bool s_bgft_ready = false;
  static BgftHeap s_heap{MAP_FAILED, 1024 * 1024};
  static int (*s_init)(BgftHeap *) = nullptr;
  static int (*s_reg_local)(BgftParamEx *, int *) = nullptr;
  static int (*s_reg_remote)(BgftParam *, int *) = nullptr;
  static int (*s_start)(int) = nullptr;

  std::lock_guard<std::mutex> lk(s_bgft_mu);
  if (!s_bgft_ready) {
    uint32_t bh = 0;
    if (kernel_dynlib_handle(-1, "libSceBgft.sprx", &bh) != 0) {
      const int loaded = sceKernelLoadStartModule(
          "/system/common/lib/libSceBgft.sprx", 0, nullptr, 0, 0, nullptr);
      if (loaded >= 0)
        bh = static_cast<uint32_t>(loaded);
    }
    if (bh == 0) {
      LOG_WARN("[daemon-pkg] failed to load libSceBgft.sprx");
      return false;
    }
    s_init = reinterpret_cast<int (*)(BgftHeap *)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceInit"));
    s_reg_local = reinterpret_cast<int (*)(BgftParamEx *, int *)>(
        kernel_dynlib_dlsym(-1, bh,
                            "sceBgftServiceIntDownloadRegisterTaskByStorageEx"));
    s_reg_remote = reinterpret_cast<int (*)(BgftParam *, int *)>(
        kernel_dynlib_dlsym(-1, bh,
                            "sceBgftServiceIntDebugDownloadRegisterPkg"));
    s_start = reinterpret_cast<int (*)(int)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceDownloadStartTask"));
    if (!s_init || !s_start || (!s_reg_remote && !s_reg_local)) {
      LOG_WARN("[daemon-pkg] missing BGFT exports");
      return false;
    }
    if (s_heap.heap == MAP_FAILED) {
      s_heap.heap = ::mmap(nullptr, s_heap.size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANON, -1, 0);
      if (s_heap.heap == MAP_FAILED)
        return false;
    }
    const int irc = s_init(&s_heap);
    if (irc != 0 && static_cast<uint32_t>(irc) != 0x80990001u) {
      LOG_WARN("[daemon-pkg] sceBgftServiceInit failed rc=0x%x",
               static_cast<unsigned>(irc));
      return false;
    }
    s_bgft_ready = true;
  }

  if (is_http && !s_reg_remote) {
    LOG_WARN("[daemon-pkg] missing BGFT remote register export");
    return false;
  }
  if (!is_http && !s_reg_local) {
    LOG_WARN("[daemon-pkg] missing BGFT local register export");
    return false;
  }

  int uid = 0x10000000;
  (void)sceUserServiceGetForegroundUser(&uid);
  BgftParamEx pex{};
  pex.param = {uid,
               5,
               content_id.c_str(),
               uri.c_str(),
               "",
               disp.c_str(),
               "",
               "",
               0x10000u,
               "0",
               "",
               "",
               "",
               pkg_size};
  pex.slot = 0;
  int task_id = -1;
  int rc = is_http ? s_reg_remote(&pex.param, &task_id)
                   : s_reg_local(&pex, &task_id);
  if (rc != 0 || task_id < 0) {
    LOG_WARN("[daemon-pkg] BGFT %s register failed (%s) rc=0x%x",
             is_http ? "remote" : "local", uri.c_str(),
             static_cast<unsigned>(rc));
    return false;
  }
  rc = s_start(task_id);
  if (rc != 0) {
    LOG_WARN("[daemon-pkg] BGFT start task=%d failed rc=0x%x", task_id,
             static_cast<unsigned>(rc));
    return false;
  }
  LOG_INFO("[daemon-pkg] BGFT %s install started: %s (task=%d)",
           is_http ? "HTTP" : "local", disp.c_str(), task_id);
  return true;
}

class Ps5AppInstBgftAdapter final : public PkgInstallBackend {
public:
  bool install(const std::string &uri, const std::string &content_id,
               uint64_t pkg_size) override {
    struct MetaInfo {
      const char *uri;
      const char *ex_uri;
      const char *playgo_scenario_id;
      const char *content_id;
      const char *content_name;
      const char *icon_url;
    };
    struct AppInstallPkgInfo {
      char content_id[0x30];
      int content_type;
      int content_platform;
    };
    struct PlayGoInfo {
      char languages[30][8];
      char playgo_scenario_ids[64][3];
      char content_ids[64][0x30];
      unsigned char unknown[6480];
    };
    using InitFn = int (*)();
    using InstallFn = int (*)(MetaInfo *, AppInstallPkgInfo *, PlayGoInfo *);

    const size_t sl = uri.find_last_of('/');
    std::string disp = (sl == std::string::npos) ? uri : uri.substr(sl + 1);
    const size_t qm = disp.find_first_of("?#");
    if (qm != std::string::npos)
      disp.resize(qm);
    if (disp.empty())
      disp = "Package";

    static std::mutex s_appinst_mu;
    static uint32_t s_handle = 0;
    static InitFn s_init = nullptr;
    static InstallFn s_install = nullptr;
    static bool s_ready = false;

    bool appinst_ok = false;
    {
      std::lock_guard<std::mutex> lk(s_appinst_mu);
      if (!s_ready) {
        if (s_handle == 0 &&
            kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &s_handle) !=
                0) {
          const int loaded = sceKernelLoadStartModule(
              "/system/common/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, 0,
              nullptr);
          if (loaded >= 0) {
            s_handle = static_cast<uint32_t>(loaded);
          } else {
            LOG_WARN("[daemon-pkg] load libSceAppInstUtil.sprx failed rc=0x%x",
                     static_cast<unsigned>(loaded));
          }
        }
        if (s_handle != 0) {
          s_init = reinterpret_cast<InitFn>(
              kernel_dynlib_dlsym(-1, s_handle, "sceAppInstUtilInitialize"));
          s_install = reinterpret_cast<InstallFn>(kernel_dynlib_dlsym(
              -1, s_handle, "sceAppInstUtilInstallByPackage"));
          if (s_init && s_install) {
            const int irc = s_init();
            if (irc == 0)
              s_ready = true;
            else
              LOG_WARN("[daemon-pkg] sceAppInstUtilInitialize failed rc=0x%x",
                       static_cast<unsigned>(irc));
          }
        }
      }
      if (s_ready) {
        struct AppInstAuthGuard {
          bool active = false;
          AppInstAuthGuard() { active = max_auth_acquire(SHELLCORE_AUTHID); }
          ~AppInstAuthGuard() {
            if (active)
              max_auth_release();
          }
        };

        auto playgo = std::make_unique<PlayGoInfo>();
        AppInstallPkgInfo pkg_info{};
        MetaInfo meta{uri.c_str(), "", "", "", disp.c_str(), ""};
        int rc = -1;
        {
          AppInstAuthGuard auth;
          rc = s_install(&meta, &pkg_info, playgo.get());
        }
        if (rc == 0) {
          LOG_INFO("[daemon-pkg] Install started: %s", uri.c_str());
          appinst_ok = true;
        } else {
          LOG_WARN("[daemon-pkg] sceAppInstUtilInstallByPackage(%s) failed rc=0x%x",
                   uri.c_str(), static_cast<unsigned>(rc));
        }
      }
    }
    if (appinst_ok)
      return true;
    if (PkgInstaller::is_http_uri(uri)) {
      return daemon_ps5_bgft_install(uri, disp, content_id, pkg_size, true);
    }
    if (!content_id.empty() && pkg_size > 0) {
      return daemon_ps5_bgft_install(uri, disp, content_id, pkg_size, false);
    }
    return false;
  }
};

class ShellUiFallbackAdapter final : public PkgInstallBackend {
public:
  bool install(const std::string &uri, const std::string &,
               uint64_t) override {
    return plugin_ui_bridge::send_install_pkg_fallback(uri);
  }
};

#elif !defined(MAX_HOST_TEST) && (defined(__ORBIS__) || defined(PS4))

class Ps4BgftAdapter final : public PkgInstallBackend {
public:
  bool install(const std::string &uri, const std::string &,
               uint64_t) override {
    return max_ps4_bgft_install_pkg(uri.c_str());
  }
};

#else

class NullPkgInstallBackend final : public PkgInstallBackend {
public:
  bool install(const std::string &, const std::string &, uint64_t) override {
    return false;
  }
};

#endif

} // namespace

PkgInstaller::PkgInstaller(PkgInstallBackend *primary,
                           PkgInstallBackend *fallback,
                           std::vector<std::string> app_roots)
    : primary_(primary), fallback_(fallback),
      app_roots_(std::move(app_roots)) {}

bool PkgInstaller::is_http_uri(const std::string &uri) {
  return uri.rfind("http://", 0) == 0 || uri.rfind("https://", 0) == 0;
}

bool PkgInstaller::is_safe_local_path(const std::string &path) {
  if (path.empty() || path[0] != '/')
    return false;
  if (path.find('\0') != std::string::npos)
    return false;
  size_t pos = 0;
  while (pos < path.size()) {
    const size_t next = path.find('/', pos);
    const size_t len =
        (next == std::string::npos) ? (path.size() - pos) : (next - pos);
    if (len == 2 && path[pos] == '.' && path[pos + 1] == '.')
      return false;
    if (next == std::string::npos)
      break;
    pos = next + 1;
  }
  return true;
}

std::string PkgInstaller::normalize_local_path(const std::string &path) {
  if (!is_safe_local_path(path))
    return {};
  std::string resolved = path;
  if (!file_exists(resolved)) {
    if (path.rfind("/user/data/", 0) == 0) {
      const std::string alt = path.substr(5); // "/data/..."
      if (file_exists(alt))
        resolved = alt;
    } else if (path.rfind("/data/", 0) == 0) {
      const std::string alt = "/user" + path;
      if (file_exists(alt))
        resolved = alt;
    }
  }
  char canonical[PATH_MAX]{};
  if (::realpath(resolved.c_str(), canonical) != nullptr &&
      is_safe_local_path(canonical)) {
    return std::string(canonical);
  }
  return resolved;
}

PkgHeaderInfo PkgInstaller::inspect_pkg_header(const std::string &path) {
  PkgHeaderInfo info{};
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return info;

  struct stat st {};
  unsigned char hdr[0x438]{};
  ssize_t got = 0;
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0x438) {
    while (got < static_cast<ssize_t>(sizeof(hdr))) {
      const ssize_t n =
          ::read(fd, hdr + got, sizeof(hdr) - static_cast<size_t>(got));
      if (n < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (n == 0)
        break;
      got += n;
    }
  }
  ::close(fd);

  if (got != static_cast<ssize_t>(sizeof(hdr)) ||
      std::memcmp(hdr, "\x7f" "CNT", 4) != 0) {
    return info;
  }

  uint64_t declared = 0;
  for (unsigned i = 0x430; i < 0x438; ++i)
    declared = (declared << 8) | hdr[i];
  info.pkg_size = (declared == static_cast<uint64_t>(st.st_size))
                      ? declared
                      : static_cast<uint64_t>(st.st_size);

  std::string cid(reinterpret_cast<const char *>(hdr + 0x40), 36);
  bool cid_ok = true;
  for (unsigned char c : cid) {
    if (!(std::isalnum(c) || c == '-' || c == '_')) {
      cid_ok = false;
      break;
    }
  }
  if (cid_ok) {
    info.content_id = cid;
    const std::string tid = cid.substr(7, 9);
    if (is_valid_title_id(tid))
      info.title_id = tid;
  }

  // Content type & flags at 0x74..0x7C:
  // 0x1e = patch, 0x1b = AC/DLC, or 0x1a with patch flags (0x00100000 | 0x40000000).
  uint32_t content_type = 0;
  for (unsigned i = 0x74; i < 0x78; ++i)
    content_type = (content_type << 8) | hdr[i];
  uint32_t flags = 0;
  for (unsigned i = 0x78; i < 0x7C; ++i)
    flags = (flags << 8) | hdr[i];
  info.is_patch_or_dlc =
      (content_type == 0x1eu) || (content_type == 0x1bu) ||
      (content_type == 0x1au && (flags & (0x00100000u | 0x40000000u)) != 0);
  info.valid = true;
  return info;
}

bool PkgInstaller::is_title_installed(const std::string &title_id) const {
  if (!is_valid_title_id(title_id))
    return false;
  for (const auto &root : app_roots_) {
    if (!root.empty() && dir_exists(root + "/" + title_id))
      return true;
  }
  return false;
}

bool PkgInstaller::is_filename_base_installed(
    std::string_view clean_name, std::string &installed_tid_out) const {
  installed_tid_out.clear();
  std::string upper(clean_name);
  for (char &c : upper)
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  if (upper.find("PATCH") != std::string::npos ||
      upper.find("UPDATE") != std::string::npos ||
      upper.find("DLC") != std::string::npos) {
    return false;
  }
  for (const char *pfx : {"PPSA", "CUSA"}) {
    const size_t p = upper.find(pfx);
    if (p != std::string::npos && p + 9 <= upper.size()) {
      const std::string cand = upper.substr(p, 9);
      if (is_valid_title_id(cand) && is_title_installed(cand)) {
        installed_tid_out = cand;
        return true;
      }
    }
  }
  return false;
}

PkgInstallResult PkgInstaller::install(const PkgInstallRequest &req) const {
  PkgInstallResult res{};
  if (req.path.empty()) {
    res.status = PkgInstallStatus::InvalidPath;
    res.message = "Empty package path";
    return res;
  }

  std::string target = req.path;
  std::string cid = req.content_id;
  uint64_t size = req.pkg_size;

  if (!is_http_uri(req.path)) {
    if (!is_safe_local_path(req.path)) {
      res.status = PkgInstallStatus::InvalidPath;
      res.message = "Unsafe package path";
      return res;
    }
    target = normalize_local_path(req.path);
    if (!file_exists(target)) {
      res.status = PkgInstallStatus::NotFound;
      res.normalized_path = target;
      res.message = "Package file not found";
      return res;
    }

    const PkgHeaderInfo hdr = inspect_pkg_header(target);
    if (hdr.valid) {
      if (cid.empty())
        cid = hdr.content_id;
      if (size == 0)
        size = hdr.pkg_size;
      res.title_id = hdr.title_id;
      res.is_patch_or_dlc = hdr.is_patch_or_dlc;
    }
  } else if (cid.size() >= 16) {
    const std::string tid = cid.substr(7, 9);
    if (is_valid_title_id(tid))
      res.title_id = tid;
  }

  res.normalized_path = target;
  res.content_id = cid;

  if (!req.force && !res.is_patch_or_dlc && !res.title_id.empty() &&
      is_title_installed(res.title_id)) {
    res.status = PkgInstallStatus::AlreadyInstalled;
    res.message = "Already installed (" + res.title_id + ")";
    return res;
  }

  bool ok = false;
  if (primary_)
    ok = primary_->install(target, cid, size);
  if (!ok && fallback_)
    ok = fallback_->install(target, cid, size);

  if (ok) {
    res.status = PkgInstallStatus::Started;
    res.message = "Install started";
  } else {
    res.status = PkgInstallStatus::BackendFailed;
    res.message = "Package install backend failed";
  }
  return res;
}

PkgInstaller &default_pkg_installer() {
#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
  static Ps5AppInstBgftAdapter primary;
  static ShellUiFallbackAdapter fallback;
  static PkgInstaller instance(&primary, &fallback);
  return instance;
#elif !defined(MAX_HOST_TEST) && (defined(__ORBIS__) || defined(PS4))
  static Ps4BgftAdapter primary;
  static PkgInstaller instance(&primary, nullptr);
  return instance;
#else
  static NullPkgInstallBackend primary;
  static PkgInstaller instance(&primary, nullptr);
  return instance;
#endif
}

PkgInstallResult install_pkg(const PkgInstallRequest &req) {
  return default_pkg_installer().install(req);
}

} // namespace max::daemon
