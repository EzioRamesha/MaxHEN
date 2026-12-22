/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) compatibility shims for PS5-only system symbols referenced by
 * the shared daemon codebase.
 */

#include <max/kernel_sdk.h>
#include <max/log.h>

#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <mutex>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

extern "C" int sceKernelLoadStartModule(const char *, size_t, const void *,
                                        uint32_t, void *, int *);

namespace {
struct Ps4BgftParam {
  int user_id;
  int entitlement_type;
  const char *id;
  const char *url;
  const char *extra_url;
  const char *name;
  const char *icon;
  const char *sku;
  uint32_t option;
  const char *scenario;
  const char *release;
  const char *type;
  const char *subtype;
  uint64_t size;
};

struct Ps4BgftParamEx {
  Ps4BgftParam param;
  uint32_t slot;
};

struct Ps4BgftHeap {
  void *heap;
  size_t size;
};

struct Ps4BgftProgress {
  uint32_t bits;
  int error;
  uint64_t length, transferred, length_total, transferred_total;
  uint32_t index, count, remaining, remaining_total;
  int preparing, copying;
};

static_assert(sizeof(Ps4BgftParam) == 104, "PS4 BGFT param ABI mismatch");
static_assert(sizeof(Ps4BgftParamEx) == 112, "PS4 BGFT param_ex ABI mismatch");
static_assert(sizeof(Ps4BgftProgress) == 64, "PS4 BGFT progress ABI mismatch");

struct Ps4BgftState {
  std::mutex mu;
  bool ready = false;
  Ps4BgftHeap mem{MAP_FAILED, 1024 * 1024};
  int (*init)(Ps4BgftHeap *) = nullptr;
  int (*reg_local)(Ps4BgftParamEx *, int *) = nullptr;
  int (*reg_remote)(Ps4BgftParam *, int *) = nullptr;
  int (*start)(int) = nullptr;
  int (*progress)(int, Ps4BgftProgress *) = nullptr;
  int (*stop)(int) = nullptr;
  int (*unregister)(int) = nullptr;
  int (*find)(const char *, int, int *) = nullptr;
  int (*user_init)(void *) = nullptr;
  int (*user_fg)(int *) = nullptr;
} g_bgft;

bool ensure_bgft_ready() {
  if (g_bgft.ready)
    return true;

  uint32_t bgft_handle = 0;
  if (kernel_dynlib_handle(-1, "libSceBgft.sprx", &bgft_handle) != 0) {
    const int sysmod = sceKernelLoadStartModule(
        "/system/common/lib/libSceSysmodule.sprx", 0, nullptr, 0, nullptr,
        nullptr);
    if (sysmod >= 0) {
      using LoadInternalFn = int (*)(uint32_t);
      auto load_internal = reinterpret_cast<LoadInternalFn>(kernel_dynlib_dlsym(
          -1, static_cast<uint32_t>(sysmod), "sceSysmoduleLoadModuleInternal"));
      if (load_internal)
        (void)load_internal(0x8000002au);
    }
    if (kernel_dynlib_handle(-1, "libSceBgft.sprx", &bgft_handle) != 0) {
      const int loaded = sceKernelLoadStartModule(
          "/system/common/lib/libSceBgft.sprx", 0, nullptr, 0, nullptr,
          nullptr);
      if (loaded >= 0)
        bgft_handle = static_cast<uint32_t>(loaded);
    }
  }
  if (bgft_handle == 0) {
    LOG_ERROR("[PS4-PKG] Failed to load libSceBgft.sprx");
    return false;
  }

  g_bgft.init = reinterpret_cast<int (*)(Ps4BgftHeap *)>(
      kernel_dynlib_dlsym(-1, bgft_handle, "sceBgftServiceInit"));
  g_bgft.reg_local = reinterpret_cast<int (*)(Ps4BgftParamEx *, int *)>(
      kernel_dynlib_dlsym(-1, bgft_handle,
                          "sceBgftServiceIntDownloadRegisterTaskByStorageEx"));
  g_bgft.reg_remote = reinterpret_cast<int (*)(Ps4BgftParam *, int *)>(
      kernel_dynlib_dlsym(-1, bgft_handle,
                          "sceBgftServiceIntDebugDownloadRegisterPkg"));
  g_bgft.start = reinterpret_cast<int (*)(int)>(
      kernel_dynlib_dlsym(-1, bgft_handle, "sceBgftServiceDownloadStartTask"));
  g_bgft.progress = reinterpret_cast<int (*)(int, Ps4BgftProgress *)>(
      kernel_dynlib_dlsym(-1, bgft_handle, "sceBgftServiceDownloadGetProgress"));
  g_bgft.stop = reinterpret_cast<int (*)(int)>(
      kernel_dynlib_dlsym(-1, bgft_handle, "sceBgftServiceDownloadStopTask"));
  g_bgft.unregister = reinterpret_cast<int (*)(int)>(kernel_dynlib_dlsym(
      -1, bgft_handle, "sceBgftServiceIntDownloadUnregisterTask"));
  g_bgft.find = reinterpret_cast<int (*)(const char *, int, int *)>(
      kernel_dynlib_dlsym(-1, bgft_handle,
                          "sceBgftServiceDownloadFindTaskByContentId"));

  if (!g_bgft.init || !g_bgft.reg_local || !g_bgft.start) {
    LOG_ERROR("[PS4-PKG] Missing BGFT exports");
    return false;
  }

  const int user_mod = sceKernelLoadStartModule(
      "/system/common/lib/libSceUserService.sprx", 0, nullptr, 0, nullptr,
      nullptr);
  if (user_mod >= 0) {
    g_bgft.user_init = reinterpret_cast<int (*)(void *)>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(user_mod), "sceUserServiceInitialize"));
    g_bgft.user_fg = reinterpret_cast<int (*)(int *)>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(user_mod),
        "sceUserServiceGetForegroundUser"));
  }

  if (g_bgft.mem.heap == MAP_FAILED) {
    g_bgft.mem.heap = mmap(nullptr, g_bgft.mem.size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_bgft.mem.heap == MAP_FAILED) {
      LOG_ERROR("[PS4-PKG] Failed to allocate BGFT heap");
      return false;
    }
  }

  const int rc = g_bgft.init(&g_bgft.mem);
  if (rc != 0 && static_cast<uint32_t>(rc) != 0x80990002u) {
    LOG_ERROR("[PS4-PKG] sceBgftServiceInit failed: 0x%08x",
              static_cast<unsigned>(rc));
    return false;
  }

  g_bgft.ready = true;
  LOG_INFO("[PS4-PKG] BGFT initialized");
  return true;
}

bool read_ps4_pkg_meta(const char *raw_path, std::string &canon_path,
                       std::string &content_id, uint64_t &pkg_size,
                       bool &is_patch) {
  if (!raw_path || !raw_path[0])
    return false;
  char resolved[PATH_MAX]{};
  canon_path = realpath(raw_path, resolved) ? resolved : raw_path;

  const int fd = open(canon_path.c_str(), O_RDONLY);
  if (fd < 0) {
    LOG_ERROR("[PS4-PKG] open(%s) failed: %s", canon_path.c_str(),
              strerror(errno));
    return false;
  }

  struct stat st {};
  unsigned char hdr[0x438]{};
  ssize_t got = 0;
  if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0x2000) {
    while (got < static_cast<ssize_t>(sizeof(hdr))) {
      const ssize_t n = read(fd, hdr + got, sizeof(hdr) - static_cast<size_t>(got));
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
  close(fd);

  if (got != static_cast<ssize_t>(sizeof(hdr)) ||
      std::memcmp(hdr, "\x7f" "CNT", 4) != 0) {
    LOG_ERROR("[PS4-PKG] Invalid PS4 PKG header: %s", canon_path.c_str());
    return false;
  }

  uint64_t declared = 0;
  for (unsigned i = 0x430; i < 0x438; ++i)
    declared = (declared << 8) | hdr[i];
  if (declared > 0 && declared != static_cast<uint64_t>(st.st_size)) {
    LOG_ERROR("[PS4-PKG] Truncated/incomplete PKG %s (declared=%llu actual=%llu)",
              canon_path.c_str(), static_cast<unsigned long long>(declared),
              static_cast<unsigned long long>(st.st_size));
    return false;
  }
  pkg_size = static_cast<uint64_t>(st.st_size);

  content_id.assign(reinterpret_cast<const char *>(hdr + 0x40), 36);
  for (unsigned char c : content_id) {
    if (!(std::isalnum(c) || c == '-' || c == '_')) {
      LOG_ERROR("[PS4-PKG] Invalid content ID in %s", canon_path.c_str());
      return false;
    }
  }
  if (canon_path.compare(0, 6, "/data/") == 0)
    canon_path = "/user" + canon_path;
  uint32_t flags = 0;
  for (unsigned i = 0x78; i < 0x7C; ++i)
    flags = (flags << 8) | hdr[i];
  is_patch = (std::memcmp(hdr + 0x74, "\x00\x00\x00\x1e", 4) == 0) ||
             (std::memcmp(hdr + 0x74, "\x00\x00\x00\x1a", 4) == 0 &&
              (flags & (0x00100000u | 0x40000000u)) != 0);
  return true;
}

bool resolve_ps4_update_slot(const std::string &content_id, uint32_t &slot) {
  if (content_id.size() < 16)
    return false;
  static int appinst_mod = -1;
  static bool appinst_init = false;
  if (appinst_mod < 0) {
    appinst_mod = sceKernelLoadStartModule(
        "/system/common/lib/libSceAppInstUtil.sprx", 0, nullptr, 0, nullptr,
        nullptr);
  }
  if (appinst_mod < 0)
    return false;
  auto init_fn = reinterpret_cast<int (*)()>(kernel_dynlib_dlsym(
      -1, static_cast<uint32_t>(appinst_mod), "sceAppInstUtilInitialize"));
  auto slot_fn = reinterpret_cast<int (*)(const char *, uint32_t *)>(
      kernel_dynlib_dlsym(-1, static_cast<uint32_t>(appinst_mod),
                          "sceAppInstUtilGetPrimaryAppSlot"));
  if (!init_fn || !slot_fn)
    return false;
  if (!appinst_init) {
    (void)init_fn();
    appinst_init = true;
  }
  const std::string title = content_id.substr(7, 9);
  const int rc = slot_fn(title.c_str(), &slot);
  if (rc != 0) {
    LOG_WARN("[PS4-PKG] sceAppInstUtilGetPrimaryAppSlot(%s) failed: 0x%08x",
             title.c_str(), static_cast<unsigned>(rc));
    return false;
  }
  return true;
}
} // namespace

extern "C" bool max_ps4_bgft_install_pkg_ex(const char *pkg_path,
                                              int *out_task_id) {
  if (out_task_id)
    *out_task_id = -1;
  if (!pkg_path || !pkg_path[0])
    return false;
  const bool remote_url = std::strncmp(pkg_path, "http://", 7) == 0 ||
                          std::strncmp(pkg_path, "https://", 8) == 0;
  std::string path = pkg_path;
  std::string content_id;
  uint64_t size = 0;
  bool is_patch = false;
  if (!remote_url &&
      !read_ps4_pkg_meta(pkg_path, path, content_id, size, is_patch))
    return false;

  std::lock_guard<std::mutex> lk(g_bgft.mu);
  if (!ensure_bgft_ready())
    return false;
  if (remote_url && !g_bgft.reg_remote) {
    LOG_ERROR("[PS4-PKG] Missing sceBgftServiceIntDebugDownloadRegisterPkg");
    return false;
  }

  int user_id = 0x10000000;
  if (g_bgft.user_fg) {
    int rc = g_bgft.user_fg(&user_id);
    if (rc < 0 && g_bgft.user_init) {
      uint32_t prio = 0x100;
      (void)g_bgft.user_init(&prio);
      rc = g_bgft.user_fg(&user_id);
    }
    if (rc < 0)
      user_id = 0x10000000;
  }

  std::string name = path;
  if (remote_url) {
    const size_t q = name.find_first_of("?#");
    if (q != std::string::npos)
      name.resize(q);
  }
  const size_t slash = name.find_last_of('/');
  if (slash != std::string::npos)
    name = name.substr(slash + 1);
  if (name.size() > 255)
    name.resize(255);
  if (name.empty())
    name = "Package";

  Ps4BgftParamEx params{};
  params.param = {user_id,         5,
                  content_id.c_str(), path.c_str(),
                  "",              name.c_str(),
                  "",              "",
                  0x10000u,        "0",
                  "",              "",
                  "",              size};
  params.slot = 0;
  if (!remote_url && is_patch)
    (void)resolve_ps4_update_slot(content_id, params.slot);

  int task_id = -1;
  int rc = remote_url ? g_bgft.reg_remote(&params.param, &task_id)
                      : g_bgft.reg_local(&params, &task_id);
  const uint32_t urc = static_cast<uint32_t>(rc);
  if ((urc == 0x80990086u || urc == 0x80990015u) && !content_id.empty() &&
      g_bgft.find && g_bgft.unregister) {
    bool cleared = false;
    for (int sub_type = 0; sub_type < 5; ++sub_type) {
      int stale_task = -1;
      if (g_bgft.find(content_id.c_str(), sub_type, &stale_task) == 0 &&
          stale_task >= 0) {
        if (g_bgft.progress) {
          Ps4BgftProgress prog{};
          if (g_bgft.progress(stale_task, &prog) == 0 && prog.error == 0) {
            LOG_INFO("[PS4-PKG] Preserving active task %d for %s (sub=%d)",
                     stale_task, content_id.c_str(), sub_type);
            continue;
          }
        }
        if (g_bgft.stop)
          (void)g_bgft.stop(stale_task);
        if (g_bgft.unregister(stale_task) == 0) {
          cleared = true;
          LOG_INFO("[PS4-PKG] Released failed duplicate task %d for %s (sub=%d)",
                   stale_task, content_id.c_str(), sub_type);
        }
      }
    }
    if (cleared) {
      task_id = -1;
      rc = remote_url ? g_bgft.reg_remote(&params.param, &task_id)
                      : g_bgft.reg_local(&params, &task_id);
    }
  }
  if (rc != 0 || task_id < 0) {
    LOG_ERROR("[PS4-PKG] Register failed for %s: 0x%08x", path.c_str(),
              static_cast<unsigned>(rc));
    return false;
  }

  rc = g_bgft.start(task_id);
  if (rc != 0) {
    LOG_ERROR("[PS4-PKG] Start failed for %s (task=%d): 0x%08x", path.c_str(),
              task_id, static_cast<unsigned>(rc));
    if (g_bgft.stop)
      (void)g_bgft.stop(task_id);
    if (g_bgft.unregister)
      (void)g_bgft.unregister(task_id);
    return false;
  }

  if (out_task_id)
    *out_task_id = task_id;
  LOG_INFO("[PS4-PKG] BGFT install started: %s (%s, task=%d)", name.c_str(),
           content_id.c_str(), task_id);
  return true;
}

extern "C" bool max_ps4_bgft_install_pkg(const char *pkg_path) {
  return max_ps4_bgft_install_pkg_ex(pkg_path, nullptr);
}

extern "C" bool max_ps4_bgft_poll_task(int task_id, bool *out_done,
                                       bool *out_ok) {
  if (out_done)
    *out_done = false;
  if (out_ok)
    *out_ok = false;
  if (task_id < 0)
    return false;
  std::lock_guard<std::mutex> lk(g_bgft.mu);
  if (!g_bgft.ready || !g_bgft.progress)
    return false;
  Ps4BgftProgress prog{};
  const int rc = g_bgft.progress(task_id, &prog);
  if (rc != 0) {
    if (out_done)
      *out_done = true;
    return true;
  }
  if (prog.error != 0) {
    if (out_done)
      *out_done = true;
    if (out_ok)
      *out_ok = false;
    return true;
  }
  if (prog.length_total > 0 && prog.transferred_total >= prog.length_total) {
    if (out_done)
      *out_done = true;
    if (out_ok)
      *out_ok = true;
  }
  return true;
}

namespace {
std::mutex g_audio_mod_mu;
int g_audio_mod = -1;
int ensure_audio_mod() {
  std::lock_guard<std::mutex> lk(g_audio_mod_mu);
  if (g_audio_mod >= 0)
    return g_audio_mod;
  g_audio_mod = sceKernelLoadStartModule(
      "/system/common/lib/libSceAudioOut.sprx", 0, nullptr, 0, nullptr, nullptr);
  return g_audio_mod;
}
template <typename Fn> Fn resolve_audio(const char *sym) {
  const int mod = ensure_audio_mod();
  if (mod < 0)
    return nullptr;
  return reinterpret_cast<Fn>(
      kernel_dynlib_dlsym(-1, static_cast<uint32_t>(mod), sym));
}
} // namespace

extern "C" {

typedef struct {
  uint64_t pad0;
  char version_str[0x1C];
  uint32_t version;
  uint64_t pad1;
} OrbisSwVerShim;

int sceKernelGetProsperoSystemSwVersion(OrbisSwVerShim *ver) {
  if (!ver)
    return -1;
  std::memset(ver, 0, sizeof(*ver));
  const uint32_t raw = kernel_get_fw_version();
  const uint32_t normalized = (raw <= 0xFFFFu) ? (raw << 16) : raw;
  ver->version = normalized;
  const unsigned major = (normalized >> 24) & 0xFFu;
  const unsigned minor = (normalized >> 16) & 0xFFu;
  std::snprintf(ver->version_str, sizeof(ver->version_str), "%02x.%02x", major,
                minor);
  return 0;
}

int sceKernelTerminateProcess(int pid) {
  return (pid > 1) ? kill(static_cast<pid_t>(pid), SIGKILL) : -1;
}

int sceNotificationSend(int, bool, const char *) {
  // Return -1 so libmax_platform falls back to native PS4
  // sceKernelSendNotificationRequest toasts.
  return -1;
}

int sceLncUtilLaunchApp(const char *, const char *const *, void *) {
  return -1;
}

int sceAudioOutAttachToApplicationByPid(int) { return 0; }
int sceAudioOutDetachFromApplicationByPid(int) { return 0; }

int sceAudioOutInit(void) {
  static auto fn = resolve_audio<int (*)(void)>("sceAudioOutInit");
  return fn ? fn() : -1;
}
int sceAudioOutOpen(int uid, int type, int index, uint32_t len, uint32_t freq,
                    uint32_t param) {
  static auto fn =
      resolve_audio<int (*)(int, int, int, uint32_t, uint32_t, uint32_t)>(
          "sceAudioOutOpen");
  return fn ? fn(uid, type, index, len, freq, param) : -1;
}
int sceAudioOutOutput(int handle, const void *ptr) {
  static auto fn =
      resolve_audio<int (*)(int, const void *)>("sceAudioOutOutput");
  return fn ? fn(handle, ptr) : -1;
}
int sceAudioOutSetVolume(int handle, int flag, int *vol) {
  static auto fn =
      resolve_audio<int (*)(int, int, int *)>("sceAudioOutSetVolume");
  return fn ? fn(handle, flag, vol) : -1;
}
int sceAudioOutGetPortState(int handle, void *state) {
  static auto fn =
      resolve_audio<int (*)(int, void *)>("sceAudioOutGetPortState");
  return fn ? fn(handle, state) : -1;
}
int sceAudioOutClose(int handle) {
  static auto fn = resolve_audio<int (*)(int)>("sceAudioOutClose");
  return fn ? fn(handle) : -1;
}

int _sceApplicationGetAppId(int, uint32_t *app_id) {
  if (app_id)
    *app_id = 0;
  return -1;
}

int elfldr_sanity_check(uint8_t *elf, size_t size) {
  if (!elf || size < sizeof(Elf64_Ehdr))
    return -1;
  return (std::memcmp(elf, ELFMAG, SELFMAG) == 0 && elf[EI_CLASS] == ELFCLASS64)
             ? 0
             : -1;
}

int elfldr_spawn(const char *, int, uint8_t *, size_t) { return -1; }

int sceSystemServiceGetAppIdOfRunningBigApp(void) {
  static auto fn = []() -> int (*)(void) {
    const int mod = sceKernelLoadStartModule(
        "/system/common/lib/libSceSystemService.sprx", 0, nullptr, 0, nullptr,
        nullptr);
    if (mod < 0)
      return nullptr;
    return reinterpret_cast<int (*)(void)>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(mod),
        "sceSystemServiceGetAppIdOfRunningBigApp"));
  }();
  return fn ? fn() : -1;
}

int posix_fadvise(int, off_t, off_t, int) { return 0; }
int posix_fallocate(int, off_t, off_t) { return 0; }

} // extern "C"
