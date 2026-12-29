/* Copyright (C) 2026 MaxHEN
 *
 * Deep daemon-owned PKG Installer module + platform backend adapters.
 */
#include "daemon_pkg_installer.hpp"
#include "max_thread.hpp"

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
#include <thread>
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
extern "C" bool max_ps4_bgft_install_pkg_ex(const char *pkg_path,
                                              int *out_task_id);
extern "C" bool max_ps4_bgft_poll_task(int task_id, bool *out_done,
                                       bool *out_ok);
#endif

namespace max::daemon {

namespace {
#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
std::mutex g_shellcore_auth_mu;
int g_shellcore_auth_refs = 0;

bool shellcore_auth_acquire() {
  std::lock_guard<std::mutex> lock(g_shellcore_auth_mu);
  if (g_shellcore_auth_refs == 0) {
    if (!max_auth_acquire(SHELLCORE_AUTHID))
      return false;
  }
  ++g_shellcore_auth_refs;
  return true;
}

void shellcore_auth_release() {
  std::lock_guard<std::mutex> lock(g_shellcore_auth_mu);
  if (g_shellcore_auth_refs > 0 && --g_shellcore_auth_refs == 0) {
    max_auth_release();
  }
}
#endif
} // namespace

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

extern "C" int sceUserServiceInitialize(const void *init_param);

struct Ps5BgftInstallReq {
  std::string uri;
  std::string disp;
  std::string content_id;
  std::string title_id;
  bool is_patch = false;
  uint64_t pkg_size = 0;
  bool is_http = false;
};

bool daemon_ps5_bgft_install(const Ps5BgftInstallReq &req) {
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
    uint32_t slot;
  };
  struct BgftProgress {
    unsigned int bits;
    int error;
    uint64_t length;
    uint64_t transferred;
    uint64_t length_total;
    uint64_t transferred_total;
    unsigned int num_index;
    unsigned int num_total;
    unsigned int rest_sec;
    unsigned int rest_sec_total;
    int preparing_percent;
    int local_copy_percent;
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
  static int (*s_stop)(int) = nullptr;
  static int (*s_unreg)(int) = nullptr;
  static int (*s_find)(const char *, int, int *) = nullptr;
  static int (*s_progress)(int, BgftProgress *) = nullptr;
  static int (*s_primary_slot)(const char *, uint32_t *) = nullptr;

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
    s_stop = reinterpret_cast<int (*)(int)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceDownloadStopTask"));
    s_unreg = reinterpret_cast<int (*)(int)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceIntDownloadUnregisterTask"));
    s_find = reinterpret_cast<int (*)(const char *, int, int *)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceDownloadFindTaskByContentId"));
    s_progress = reinterpret_cast<int (*)(int, BgftProgress *)>(
        kernel_dynlib_dlsym(-1, bh, "sceBgftServiceDownloadGetProgress"));
    uint32_t ah = 0;
    if (kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &ah) == 0 && ah != 0) {
      s_primary_slot = reinterpret_cast<int (*)(const char *, uint32_t *)>(
          kernel_dynlib_dlsym(-1, ah, "sceAppInstUtilGetPrimaryAppSlot"));
    }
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
    if (irc != 0 && static_cast<uint32_t>(irc) != 0x80990001u &&
        static_cast<uint32_t>(irc) != 0x80990002u) {
      LOG_WARN("[daemon-pkg] sceBgftServiceInit failed rc=0x%x",
               static_cast<unsigned>(irc));
      return false;
    }
    s_bgft_ready = true;
  }

  int uid = -1;
  if (sceUserServiceGetForegroundUser(&uid) != 0 || uid < 0) {
    (void)sceUserServiceInitialize(nullptr);
    if (sceUserServiceGetForegroundUser(&uid) != 0 || uid < 0) {
      LOG_WARN("[daemon-pkg] no foreground user for BGFT install");
      return false;
    }
  }
  BgftParamEx pex{};
  pex.param = {uid,
               5,
               req.content_id.c_str(),
               req.uri.c_str(),
               "",
               req.disp.c_str(),
               "",
               "",
               0x10000u,
               "0",
               "",
               "",
               "",
               req.pkg_size};
  pex.slot = 0;
  if (!req.is_http && req.is_patch && s_primary_slot && !req.title_id.empty()) {
    (void)s_primary_slot(req.title_id.c_str(), &pex.slot);
  }
  if (req.is_http && !s_reg_remote) {
    LOG_WARN("[daemon-pkg] BGFT remote register export unavailable; skipping HTTP BGFT");
    return false;
  }
  if (!req.is_http && !s_reg_local) {
    LOG_WARN("[daemon-pkg] BGFT local register export unavailable");
    return false;
  }
  const bool auth_ok = shellcore_auth_acquire();
  int task_id = -1;
  int rc = req.is_http ? s_reg_remote(&pex.param, &task_id)
                       : s_reg_local(&pex, &task_id);
  const uint32_t urc = static_cast<uint32_t>(rc);
  if ((urc == 0x80990086u || urc == 0x80990015u) && !req.content_id.empty() &&
      s_find && s_unreg) {
    bool cleared = false;
    for (int sub_type = 0; sub_type < 5; ++sub_type) {
      int stale_task = -1;
      if (s_find(req.content_id.c_str(), sub_type, &stale_task) == 0 &&
          stale_task >= 0) {
        if (s_progress) {
          BgftProgress prog{};
          if (s_progress(stale_task, &prog) == 0 && prog.error == 0)
            continue;
        }
        if (s_stop)
          (void)s_stop(stale_task);
        if (s_unreg(stale_task) == 0)
          cleared = true;
      }
    }
    if (cleared) {
      task_id = -1;
      rc = req.is_http ? s_reg_remote(&pex.param, &task_id)
                       : s_reg_local(&pex, &task_id);
    }
  }
  if (rc != 0 || task_id < 0) {
    if (auth_ok)
      shellcore_auth_release();
    LOG_WARN("[daemon-pkg] BGFT %s register failed (%s) rc=0x%x",
             req.is_http ? "remote" : "local", req.uri.c_str(),
             static_cast<unsigned>(rc));
    return false;
  }
  rc = s_start(task_id);
  if (rc != 0) {
    if (s_stop)
      (void)s_stop(task_id);
    if (s_unreg)
      (void)s_unreg(task_id);
    if (auth_ok)
      shellcore_auth_release();
    LOG_WARN("[daemon-pkg] BGFT start task=%d failed rc=0x%x", task_id,
             static_cast<unsigned>(rc));
    return false;
  }
  if (auth_ok)
    shellcore_auth_release();
  LOG_INFO("[daemon-pkg] BGFT %s install started: %s (task=%d)",
           req.is_http ? "HTTP" : "local", req.disp.c_str(), task_id);
  return true;
}

std::string url_encode_component(const std::string &s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() + 16);
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~' || c == '/') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0xF]);
      out.push_back(kHex[c & 0xF]);
    }
  }
  return out;
}

class Ps5AppInstBgftAdapter final : public PkgInstallBackend {
public:
  bool install(const std::string &uri, const std::string &content_id,
               uint64_t pkg_size) override {
    return install_impl(uri, content_id, {}, false, pkg_size);
  }

  bool install_ex(const PkgInstallRequest &req,
                  const PkgInstallResult &meta) override {
    return install_impl(meta.normalized_path, meta.content_id, meta.title_id,
                        meta.is_patch_or_dlc, req.pkg_size);
  }

  const std::string &last_error() const { return last_error_; }

private:
  std::string last_error_;
  bool install_impl(const std::string &uri, const std::string &content_id,
                    const std::string &title_id, bool is_patch,
                    uint64_t pkg_size) {
    last_error_.clear();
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

    const std::string tid = !title_id.empty()
                                ? title_id
                                : ((content_id.size() >= 16)
                                       ? content_id.substr(7, 9)
                                       : std::string());
    // Prefer PS5 BGFT background queue first for local PKGs so huge installs
    // run in the background without blocking Toolbox / WebUI callers.
    // If local storage registration fails (e.g. /mnt/usb0 exFAT), immediately
    // try loopback HTTP BGFT (web-file-mgr method) BEFORE synchronous AppInstUtil.
    if (!PkgInstaller::is_http_uri(uri) && !content_id.empty() && pkg_size > 0) {
      if (daemon_ps5_bgft_install(
              {uri, disp, content_id, tid, is_patch, pkg_size, false})) {
        LOG_INFO("[daemon-pkg] BGFT background install started: %s", uri.c_str());
        return true;
      }
      const std::string loopback_url =
          "http://127.0.0.1:9080/api/fs/download?path=" +
          url_encode_component(uri);
      if (daemon_ps5_bgft_install(
              {loopback_url, disp, content_id, tid, is_patch, pkg_size, true})) {
        LOG_INFO("[daemon-pkg] Loopback BGFT install started: %s", uri.c_str());
        return true;
      }
    }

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
          static constexpr const char *kAppInstDeps[] = {
              "libSceIpmi.sprx", "libSceSsl.sprx", "libSceHttp2.sprx",
              "libSceSystemService.sprx", "libSceNetCtl.sprx",
              "libSceUserService.sprx",
          };
          for (const char *dep : kAppInstDeps) {
            uint32_t dh = 0;
            if (kernel_dynlib_handle(-1, dep, &dh) != 0) {
              const std::string p = std::string("/system/common/lib/") + dep;
              (void)sceKernelLoadStartModule(p.c_str(), 0, nullptr, 0, 0, nullptr);
            }
          }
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
          AppInstAuthGuard() { active = shellcore_auth_acquire(); }
          ~AppInstAuthGuard() {
            if (active)
              shellcore_auth_release();
          }
        };

        auto playgo = std::make_unique<PlayGoInfo>();
        AppInstallPkgInfo pkg_info{};
        std::string icon_url;
        std::string appinst_uri = uri;
        if (!PkgInstaller::is_http_uri(uri)) {
          icon_url = "http://127.0.0.1:9080/api/pkgs/icon?path=" +
                     url_encode_component(uri);
          if (appinst_uri.rfind("/data/", 0) == 0)
            appinst_uri = "/user" + appinst_uri;
        }
        MetaInfo meta{appinst_uri.c_str(), "", "", content_id.c_str(), disp.c_str(),
                      icon_url.c_str()};
        int rc = -1;
        {
          AppInstAuthGuard auth;
          rc = s_install(&meta, &pkg_info, playgo.get());
        }
        if (rc != 0 && !PkgInstaller::is_http_uri(uri)) {
          const std::string loopback_url =
              "http://127.0.0.1:9080/api/fs/download?path=" +
              url_encode_component(uri);
          MetaInfo http_meta{loopback_url.c_str(), "", "", "", disp.c_str(), ""};
          AppInstallPkgInfo http_pkg_info{};
          auto http_playgo = std::make_unique<PlayGoInfo>();
          AppInstAuthGuard auth;
          rc = s_install(&http_meta, &http_pkg_info, http_playgo.get());
          if (rc == 0)
            LOG_INFO("[daemon-pkg] Loopback AppInstUtil install started: %s",
                     uri.c_str());
        }
        if (rc == 0) {
          LOG_INFO("[daemon-pkg] Install started: %s", uri.c_str());
          appinst_ok = true;
        } else {
          char hex[32]{};
          std::snprintf(hex, sizeof(hex), "0x%x", static_cast<unsigned>(rc));
          last_error_ = std::string("AppInstUtil failed (rc=") + hex + ")";
          LOG_WARN("[daemon-pkg] sceAppInstUtilInstallByPackage(%s) failed rc=%s",
                   uri.c_str(), hex);
        }
      }
    }
    if (appinst_ok)
      return true;
    if (PkgInstaller::is_http_uri(uri)) {
      if (daemon_ps5_bgft_install(
              {uri, disp, content_id, tid, is_patch, pkg_size, true})) {
        return true;
      }
      if (last_error_.empty())
        last_error_ = "BGFT HTTP register/start failed";
      return false;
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
  bool install_ex(const PkgInstallRequest &,
                  const PkgInstallResult &meta) override {
    int tid = -1;
    const bool ok =
        max_ps4_bgft_install_pkg_ex(meta.normalized_path.c_str(), &tid);
    last_task_id_ = tid;
    return ok;
  }
  int last_task_id() const { return last_task_id_; }

private:
  mutable int last_task_id_ = -1;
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

  bool is_ps5_wrapped = false;
  if (got == static_cast<ssize_t>(sizeof(hdr)) &&
      (std::memcmp(hdr, "\x7f" "FIH", 4) == 0 ||
       std::memcmp(hdr, "\x7f" "LIH", 4) == 0)) {
    is_ps5_wrapped = true;
    const size_t off_pos =
        (hdr[1] == 'F') ? 0x58u : 0x30u;
    uint64_t cont_off = 0;
    for (unsigned i = 0; i < 8; ++i)
      cont_off |= static_cast<uint64_t>(hdr[off_pos + i]) << (i * 8);
    if (cont_off > 0 && cont_off + sizeof(hdr) <= static_cast<uint64_t>(st.st_size)) {
      const int fd2 = ::open(path.c_str(), O_RDONLY);
      if (fd2 >= 0) {
        if (::lseek(fd2, static_cast<off_t>(cont_off), SEEK_SET) ==
            static_cast<off_t>(cont_off)) {
          got = ::read(fd2, hdr, sizeof(hdr));
        }
        ::close(fd2);
      }
    }
  }

  if (got != static_cast<ssize_t>(sizeof(hdr)) ||
      std::memcmp(hdr, "\x7f" "CNT", 4) != 0) {
    return info;
  }

  if (!is_ps5_wrapped) {
    uint64_t declared = 0;
    for (unsigned i = 0x430; i < 0x438; ++i)
      declared = (declared << 8) | hdr[i];
    if (declared > 0 && declared != static_cast<uint64_t>(st.st_size)) {
      info.truncated = true;
      return info;
    }
  }
  info.pkg_size = static_cast<uint64_t>(st.st_size);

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
      upper.find("DLC") != std::string::npos ||
      upper.find("ADDON") != std::string::npos ||
      upper.find("BACKPORT") != std::string::npos) {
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

  if (is_http_uri(req.path)) {
    const size_t qm = target.find('?');
    const std::string_view path_part =
        (qm == std::string::npos) ? std::string_view(target)
                                  : std::string_view(target).substr(0, qm);
    const bool has_pkg_ext =
        path_part.size() >= 4 &&
        (path_part.substr(path_part.size() - 4) == ".pkg" ||
         path_part.substr(path_part.size() - 4) == ".PKG");
    if (!has_pkg_ext && target.find("?.pkg") == std::string::npos &&
        target.find("&.pkg") == std::string::npos) {
      target += (qm == std::string::npos) ? "?.pkg" : "&.pkg";
    }
    if (cid.size() >= 16) {
      const std::string tid = cid.substr(7, 9);
      if (is_valid_title_id(tid))
        res.title_id = tid;
    }
  } else {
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
    if (hdr.truncated) {
      res.status = PkgInstallStatus::InvalidPath;
      res.normalized_path = target;
      res.message = "Truncated or incomplete PKG";
      return res;
    }
    if (hdr.valid) {
      if (cid.empty())
        cid = hdr.content_id;
      if (size == 0)
        size = hdr.pkg_size;
      res.title_id = hdr.title_id;
      res.is_patch_or_dlc = hdr.is_patch_or_dlc;
    }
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
  PkgInstallRequest eff_req = req;
  eff_req.pkg_size = size;
  if (primary_)
    ok = primary_->install_ex(eff_req, res);
  if (!ok && fallback_)
    ok = fallback_->install_ex(eff_req, res);

#if !defined(MAX_HOST_TEST) && (defined(__ORBIS__) || defined(PS4))
  if (ok && primary_) {
    if (auto *ps4 = dynamic_cast<Ps4BgftAdapter *>(primary_))
      res.task_id = ps4->last_task_id();
  }
#endif
  if (ok) {
    res.status = PkgInstallStatus::Started;
    res.message = "Install started";
  } else {
    res.status = PkgInstallStatus::BackendFailed;
    res.message = "Package install backend failed";
#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
    if (auto *ps5 = dynamic_cast<Ps5AppInstBgftAdapter *>(primary_)) {
      if (!ps5->last_error().empty())
        res.message = ps5->last_error();
    }
#endif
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

bool install_app_title_dir(const std::string &dir_path, std::string &err_out) {
  err_out.clear();
  if (!PkgInstaller::is_safe_local_path(dir_path)) {
    err_out = "Unsafe folder path";
    return false;
  }
  const std::string norm = PkgInstaller::normalize_local_path(dir_path);
  if (!dir_exists(norm)) {
    err_out = "Folder not found";
    return false;
  }
#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
  uint32_t ah = 0;
  if (kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &ah) != 0) {
    const int loaded = sceKernelLoadStartModule(
        "/system/common/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, 0, nullptr);
    if (loaded >= 0)
      ah = static_cast<uint32_t>(loaded);
  }
  if (ah == 0) {
    err_out = "libSceAppInstUtil.sprx unavailable";
    return false;
  }
  using InitFn = int (*)();
  using InstallDirFn = int (*)(const char *, void *);
  auto init_fn = reinterpret_cast<InitFn>(
      kernel_dynlib_dlsym(-1, ah, "sceAppInstUtilInitialize"));
  auto dir_fn = reinterpret_cast<InstallDirFn>(
      kernel_dynlib_dlsym(-1, ah, "sceAppInstUtilAppInstallTitleDir"));
  if (!dir_fn) {
    err_out = "sceAppInstUtilAppInstallTitleDir export missing";
    return false;
  }
  if (init_fn)
    (void)init_fn();
  const bool auth_ok = shellcore_auth_acquire();
  const int rc = dir_fn(norm.c_str(), nullptr);
  if (auth_ok)
    shellcore_auth_release();
  if (rc != 0) {
    char hex[32]{};
    std::snprintf(hex, sizeof(hex), "0x%08x", static_cast<unsigned>(rc));
    err_out = std::string("AppInstUtilAppInstallTitleDir failed (") + hex + ")";
    return false;
  }
  return true;
#else
  err_out = "Game folder install is PS5-only";
  return false;
#endif
}

bool PkgInstaller::is_staged_pkg_path(const std::string &path) {
  return path.rfind("/data/MaxHEN/pkgs/", 0) == 0 &&
         path.find("..") == std::string::npos;
}

namespace {
struct PkgTrackedStatus {
  std::string path;
  std::string content_id;
  std::string title_id;
  std::string state;
};
std::mutex g_pkg_status_mu;
std::vector<PkgTrackedStatus> g_pkg_statuses;

void update_pkg_tracked_status(const std::string &path, const std::string &cid,
                               const std::string &tid,
                               const std::string &state) {
  std::lock_guard<std::mutex> lk(g_pkg_status_mu);
  for (auto &it : g_pkg_statuses) {
    if (it.path == path || (!cid.empty() && it.content_id == cid)) {
      it.state = state;
      return;
    }
  }
  if (g_pkg_statuses.size() >= 16)
    g_pkg_statuses.erase(g_pkg_statuses.begin());
  g_pkg_statuses.push_back({path, cid, tid, state});
}

std::string json_esc_local(const std::string &s) {
  std::string out;
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) >= 0x20) {
      out += c;
    }
  }
  return out;
}
} // namespace

std::string pkg_install_status_json() {
  std::lock_guard<std::mutex> lk(g_pkg_status_mu);
  std::string j = "{\"ok\":true,\"items\":[";
  for (size_t i = 0; i < g_pkg_statuses.size(); ++i) {
    if (i > 0)
      j += ",";
    const auto &it = g_pkg_statuses[i];
    j += "{\"path\":\"" + json_esc_local(it.path) + "\",\"content_id\":\"" +
         json_esc_local(it.content_id) + "\",\"title_id\":\"" +
         json_esc_local(it.title_id) + "\",\"state\":\"" +
         json_esc_local(it.state) + "\"}";
  }
  j += "]}";
  return j;
}

void schedule_post_install_cleanup(const PkgInstallResult &res,
                                   bool delete_after) {
  if (res.status != PkgInstallStatus::Started)
    return;
  update_pkg_tracked_status(res.normalized_path, res.content_id, res.title_id,
                            "started");
#if !defined(MAX_HOST_TEST) && !defined(__ORBIS__) && !defined(PS4)
  if (res.content_id.empty()) {
    return;
  }
  const std::string cid = res.content_id;
  const std::string tid = res.title_id;
  const std::string path = res.normalized_path;
  const bool should_unlink =
      delete_after && PkgInstaller::is_staged_pkg_path(res.normalized_path);
  (void)max::daemon::spawn_detached_with_stack([cid, tid, path, should_unlink]() {
    struct alignas(16) StatusBuf {
      uint8_t bytes[4096];
    };
    uint32_t ah = 0;
    if (kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &ah) != 0 || ah == 0)
      return;
    using StatusFn = int (*)(const char *, void *);
    auto fn = reinterpret_cast<StatusFn>(
        kernel_dynlib_dlsym(-1, ah, "sceAppInstUtilGetInstallStatus"));
    if (!fn)
      return;
    for (int i = 0; i < 1800; ++i) {
      ::sleep(2);
      StatusBuf buf{};
      const bool auth_ok = shellcore_auth_acquire();
      const int rc = fn(cid.c_str(), buf.bytes);
      if (auth_ok)
        shellcore_auth_release();
      if (rc != 0)
        break;
      const char *st_str = reinterpret_cast<const char *>(buf.bytes);
      update_pkg_tracked_status(path, cid, tid, st_str);
      if (std::strcmp(st_str, "playable") == 0 ||
          std::strcmp(st_str, "installed") == 0) {
        if (should_unlink) {
          (void)::unlink(path.c_str());
          LOG_INFO("[daemon-pkg] Deleted staged PKG after install: %s",
                   path.c_str());
        }
        break;
      }
      if (std::strcmp(st_str, "failed") == 0 ||
          std::strcmp(st_str, "error") == 0 ||
          std::strcmp(st_str, "cancelled") == 0) {
        if (should_unlink) {
          LOG_WARN("[daemon-pkg] Keeping staged PKG after install status=%s: %s",
                   st_str, path.c_str());
        }
        break;
      }
    }
  });
#elif !defined(MAX_HOST_TEST) && (defined(__ORBIS__) || defined(PS4))
  if (!delete_after || !PkgInstaller::is_staged_pkg_path(res.normalized_path)) {
    return;
  }
  if (res.task_id < 0)
    return;
  const int task_id = res.task_id;
  const std::string cid = res.content_id;
  const std::string tid = res.title_id;
  const std::string path = res.normalized_path;
  (void)max::daemon::spawn_detached_with_stack([task_id, cid, tid, path]() {
    for (int i = 0; i < 1800; ++i) {
      ::sleep(2);
      bool done = false;
      bool ok = false;
      if (!max_ps4_bgft_poll_task(task_id, &done, &ok))
        break;
      if (!done)
        continue;
      update_pkg_tracked_status(path, cid, tid, ok ? "installed" : "failed");
      if (ok) {
        (void)::unlink(path.c_str());
        LOG_INFO("[daemon-pkg] Deleted staged PS4 PKG after install: %s",
                 path.c_str());
      } else {
        LOG_WARN("[daemon-pkg] Keeping staged PS4 PKG after failed install: %s",
                 path.c_str());
      }
      break;
    }
  });
#else
  (void)delete_after;
#endif
}

} // namespace max::daemon
