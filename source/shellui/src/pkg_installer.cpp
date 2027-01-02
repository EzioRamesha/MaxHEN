/* Copyright (C) 2025 MaxHEN / LightningMods
 * PKG path validation, ShellUI view mapping, and AppInstUtil submission.
 */
#include "pkg_installer.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#ifndef MAX_HOST_TEST
#include <max/log.h>
#if !defined(__ORBIS__) && !defined(PS4)
#include <ps5/kernel.h>
#endif
#endif

namespace {

constexpr std::size_t kMaxPathLength = 512;
constexpr std::size_t kNumLanguages = 30;
constexpr std::size_t kNumPlayGoIds = 64;
constexpr std::size_t kContentIdSize = 0x30;
constexpr std::size_t kLanguageSize = 8;
constexpr std::size_t kScenarioIdSize = 3;

struct MetaInfo {
  const char *uri;
  const char *ex_uri;
  const char *playgo_scenario_id;
  const char *content_id;
  const char *content_name;
  const char *icon_url;
  std::uint64_t tail[8]{};
};

struct AppInstallPkgInfo {
  char content_id[kContentIdSize];
  int content_type;
  int content_platform;
};

struct PlayGoInfo {
  char languages[kNumLanguages][kLanguageSize];
  char playgo_scenario_ids[kNumPlayGoIds][kScenarioIdSize];
  char content_ids[kNumPlayGoIds][kContentIdSize];
  unsigned char unknown[6488];
};
static_assert(sizeof(PlayGoInfo) == 0x2708, "PlayGoInfo ABI size mismatch");

using InitializeFn = int (*)();
using InstallByPackageFn = int (*)(MetaInfo *, AppInstallPkgInfo *, PlayGoInfo *);

struct AppInstApi {
  int module_id = -1;
  InitializeFn initialize = nullptr;
  InstallByPackageFn install_by_package = nullptr;
  bool initialized = false;
};

AppInstApi g_appinst;

#ifndef MAX_HOST_TEST
extern "C" int sceKernelLoadStartModule(const char *name, std::size_t argc,
                                        const void *argv, std::uint32_t flags,
                                        std::uint32_t opt, int *result);
extern "C" int sceKernelStopUnloadModule(int handle, std::size_t argc,
                                         const void *argv, std::uint32_t flags,
                                         std::uint32_t opt, int *result);
extern "C" int sceKernelDlsym(int handle, const char *symbol, void **addrp);
#endif

bool has_prefix(std::string_view value, std::string_view prefix) {
  return value.size() >= prefix.size() &&
         value.substr(0, prefix.size()) == prefix;
}

bool has_pkg_suffix(std::string_view name) {
  if (name.size() < 5 || name.front() == '.')
    return false;
  const std::size_t start = name.size() - 4;
  return std::tolower(static_cast<unsigned char>(name[start])) == '.' &&
         std::tolower(static_cast<unsigned char>(name[start + 1])) == 'p' &&
         std::tolower(static_cast<unsigned char>(name[start + 2])) == 'k' &&
         std::tolower(static_cast<unsigned char>(name[start + 3])) == 'g';
}

int resolve_appinst_api() {
#ifdef MAX_HOST_TEST
  return -ENOSYS;
#else
  if (g_appinst.initialized)
    return 0;
  void *initialize = ::dlsym(RTLD_DEFAULT, "sceAppInstUtilInitialize");
  void *install = ::dlsym(RTLD_DEFAULT, "sceAppInstUtilInstallByPackage");
#if !defined(__ORBIS__) && !defined(PS4)
  if (!initialize || !install) {
    uint32_t dyn_h = 0;
    if (kernel_dynlib_handle(::getpid(), "libSceAppInstUtil.sprx", &dyn_h) == 0 &&
        dyn_h != 0) {
      const intptr_t init_p =
          kernel_dynlib_dlsym(::getpid(), dyn_h, "sceAppInstUtilInitialize");
      const intptr_t inst_p = kernel_dynlib_dlsym(
          ::getpid(), dyn_h, "sceAppInstUtilInstallByPackage");
      if (init_p > 0 && inst_p > 0) {
        initialize = reinterpret_cast<void *>(init_p);
        install = reinterpret_cast<void *>(inst_p);
      }
    }
  }
#endif
  if (!initialize || !install) {
    if (g_appinst.module_id < 0) {
      const std::vector<std::string> candidates =
          find_sandbox_sprx_candidates("common/lib/libSceAppInstUtil.sprx");
      int last_err = -ENOENT;
      for (const std::string &p : candidates) {
        const int id =
            sceKernelLoadStartModule(p.c_str(), 0, nullptr, 0, 0, nullptr);
        if (id >= 0) {
          g_appinst.module_id = id;
          break;
        }
        last_err = id;
      }
      if (g_appinst.module_id < 0)
        return last_err;
    }

    int rc = sceKernelDlsym(g_appinst.module_id, "sceAppInstUtilInitialize",
                            &initialize);
    if (rc != 0 || !initialize)
      return rc != 0 ? rc : -ENOENT;
    rc = sceKernelDlsym(g_appinst.module_id, "sceAppInstUtilInstallByPackage",
                        &install);
    if (rc != 0 || !install)
      return rc != 0 ? rc : -ENOENT;
  }

  g_appinst.initialize = reinterpret_cast<InitializeFn>(initialize);
  g_appinst.install_by_package = reinterpret_cast<InstallByPackageFn>(install);
  const int init_rc = g_appinst.initialize();
  if (init_rc != 0) {
    LOG_WARN("installer: sceAppInstUtilInitialize returned 0x%x; continuing",
             static_cast<unsigned>(init_rc));
  }
  g_appinst.initialized = true;
  return 0;
#endif
}

} // namespace

std::string normalize_pkg_search_path(const std::string &path) {
  const auto first = std::find_if_not(path.begin(), path.end(), [](char c) {
    return std::isspace(static_cast<unsigned char>(c));
  });
  const auto last = std::find_if_not(path.rbegin(), path.rend(), [](char c) {
    return std::isspace(static_cast<unsigned char>(c));
  }).base();
  std::string out = first < last ? std::string(first, last) : std::string();
  while (out.size() > 1 && out.back() == '/')
    out.pop_back();
  return out;
}

bool pkg_search_path_is_valid(const std::string &path) {
  if (path.size() < 5 || path.size() > kMaxPathLength || path.front() != '/' ||
      path.find_first_of(",\\\r\n") != std::string::npos)
    return false;
  if (path == "/data" || path == "/user/data")
    return true;
  std::size_t start = std::string::npos;
  if (path.rfind("/data/", 0) == 0)
    start = 6;
  else if (path.rfind("/user/data/", 0) == 0)
    start = 11;
  else if (path.rfind("/mnt/", 0) == 0)
    start = 5;
  else
    return false;
  while (start <= path.size()) {
    const std::size_t slash = path.find('/', start);
    const std::string_view part(path.data() + start,
                                (slash == std::string::npos ? path.size()
                                                            : slash) - start);
    if (part.empty() && slash == std::string::npos && start == path.size())
      return true;
    if (part.empty() || part == "." || part == "..")
      return false;
    if (slash == std::string::npos)
      break;
    start = slash + 1;
  }
  return true;
}

std::string pkg_search_path_shellui_view(const std::string &system_path) {
  if (system_path == "/user/data" || has_prefix(system_path, "/user/data/"))
    return system_path;
  if (has_prefix(system_path, "/data/"))
    return "/user" + system_path;
  if (system_path == "/data")
    return "/user/data";
  if (has_prefix(system_path, "/mnt/"))
    return "/" + system_path.substr(5);
  return {};
}

bool pkg_search_path_exists(const std::string &system_path) {
  if (!pkg_search_path_is_valid(system_path))
    return false;
  const std::string shellui_path = pkg_search_path_shellui_view(system_path);
  if (shellui_path.empty())
    return false;
  DIR *dir = ::opendir(shellui_path.c_str());
  if (!dir)
    return false;
  ::closedir(dir);
  return true;
}

bool is_http_url(std::string_view value) {
  return value.size() <= 2048 &&
         (has_prefix(value, "http://") || has_prefix(value, "https://")) &&
         value.find_first_of("\r\n") == std::string_view::npos;
}

std::uint16_t read_le16(const unsigned char *p) {
  return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

std::uint16_t read_be16(const unsigned char *p) {
  return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint64_t read_le64(const unsigned char *p) {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i)
    value |= static_cast<std::uint64_t>(p[i]) << (i * 8);
  return value;
}

std::string magic_hex(const unsigned char *p, size_t n = 4) {
  char text[32]{};
  size_t pos = 0;
  for (size_t i = 0; i < n && pos + 2 < sizeof(text); ++i) {
    const int added =
        std::snprintf(text + pos, sizeof(text) - pos, "%02x", p[i]);
    if (added <= 0)
      break;
    pos += static_cast<size_t>(added);
  }
  return std::string(text, pos);
}

bool read_pkg_content_id(const std::string &path, std::string *content_id) {
  if (!content_id)
    return false;
  content_id->clear();
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  unsigned char header[0x40 + 36]{};
  const ssize_t got = ::read(fd, header, sizeof(header));
  ::close(fd);
  if (got != static_cast<ssize_t>(sizeof(header)))
    return false;
  if (std::memcmp(header, "\x7f" "CNT", 4) != 0)
    return false;
  content_id->assign(reinterpret_cast<const char *>(header + 0x40), 36);
  return true;
}

void log_pkg_header(const std::string &path) {
#ifndef MAX_HOST_TEST
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0)
    return;
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return;
  unsigned char head[0x60]{};
  const ssize_t got = ::pread(fd, head, sizeof(head), 0);
  if (got >= 0x60) {
    const std::string magic = magic_hex(head);
    if (std::memcmp(head, "\x7f" "FIH", 4) == 0) {
      const std::uint64_t cnt_off = read_le64(head + 0x58);
      unsigned char cnt_magic[4]{};
      const ssize_t cnt_got = ::pread(fd, cnt_magic, sizeof(cnt_magic),
                                      static_cast<off_t>(cnt_off));
      LOG_INFO("installer: PKG %s magic=%s FIH ver=%u cnt=0x%llx cnt_magic=%s size=%lld",
               path.c_str(), magic.c_str(), read_le16(head + 6),
               static_cast<unsigned long long>(cnt_off),
               cnt_got == 4 ? magic_hex(cnt_magic).c_str() : "short",
               static_cast<long long>(st.st_size));
    } else if (std::memcmp(head, "\x7f" "LIH", 4) == 0) {
      const std::uint64_t cnt_off = read_le64(head + 0x30);
      unsigned char cnt_magic[4]{};
      const ssize_t cnt_got = ::pread(fd, cnt_magic, sizeof(cnt_magic),
                                      static_cast<off_t>(cnt_off));
      LOG_INFO("installer: PKG %s magic=%s LIH ver=%u cnt=0x%llx cnt_magic=%s size=%lld",
               path.c_str(), magic.c_str(), read_le16(head + 6),
               static_cast<unsigned long long>(cnt_off),
               cnt_got == 4 ? magic_hex(cnt_magic).c_str() : "short",
               static_cast<long long>(st.st_size));
    } else if (std::memcmp(head, "\x7f" "CNT", 4) == 0) {
      LOG_INFO("installer: PKG %s magic=%s CNT ver=%u size=%lld", path.c_str(),
               magic.c_str(), read_be16(head + 6),
               static_cast<long long>(st.st_size));
    } else {
      LOG_WARN("installer: PKG %s unknown magic=%s size=%lld", path.c_str(),
               magic.c_str(), static_cast<long long>(st.st_size));
    }
  }
  ::close(fd);
#else
  (void)path;
#endif
}

PkgInstallerResult install_pkg_file(const std::string &system_path,
                                    const std::string &shellui_path,
                                    const std::string &name) {
  const bool remote_url = is_http_url(system_path);
  if (!remote_url) {
    if (!has_pkg_suffix(name) || !pkg_search_path_is_valid(system_path) ||
        shellui_path.empty())
      return {false, -EINVAL, name};
    struct stat st {};
    const bool shellui_ok =
        (::stat(shellui_path.c_str(), &st) == 0 && S_ISREG(st.st_mode));
    const bool system_ok =
        !shellui_ok &&
        (::stat(system_path.c_str(), &st) == 0 && S_ISREG(st.st_mode));
    // USB paths (/mnt/usb*) are not mounted inside ShellUI's sandbox unless
    // AutoMounterWrapper maps them; let SceShellCore resolve /mnt/usb* directly.
    if (!shellui_ok && !system_ok && !has_prefix(system_path, "/mnt/usb"))
      return {false, errno ? -errno : -ENOENT, name};
  }

  static std::mutex g_install_mutex;
  std::lock_guard<std::mutex> lock(g_install_mutex);

  const int init_rc = resolve_appinst_api();
  if (init_rc != 0)
    return {false, init_rc, name};

  const std::string display_name = name.empty() ? "Package" : name;
  const std::string install_target =
      (!remote_url && has_prefix(system_path, "/user/data/"))
          ? ("/data/" + system_path.substr(11))
          : system_path;
  std::string ps4_cid;
  if (!remote_url) {
    const std::string &inspect_path =
        !shellui_path.empty() ? shellui_path : system_path;
    log_pkg_header(inspect_path);
    (void)read_pkg_content_id(inspect_path, &ps4_cid);
  }
  auto playgo = std::make_unique<PlayGoInfo>();
  AppInstallPkgInfo pkg_info{};
  MetaInfo meta{install_target.c_str(), "", "", ps4_cid.c_str(),
                display_name.c_str(), ""};
  int rc = g_appinst.install_by_package(&meta, &pkg_info, playgo.get());
  if (rc != 0 && !remote_url && !shellui_path.empty() &&
      shellui_path != install_target) {
    MetaInfo sh_meta{shellui_path.c_str(), "", "", ps4_cid.c_str(),
                     display_name.c_str(), ""};
    rc = g_appinst.install_by_package(&sh_meta, &pkg_info, playgo.get());
  }
  if (rc != 0) {
    g_appinst.initialized = false;
  }
  return {rc == 0, rc, display_name};
}

std::vector<std::string> find_sandbox_sprx_candidates(const char *rel_path) {
  const std::string rel = rel_path ? rel_path : "";
  std::vector<std::string> candidates = {
      std::string("/system/") + rel,
      std::string("/") + rel,
  };
#ifndef MAX_HOST_TEST
  if (DIR *root = ::opendir("/")) {
    struct dirent *de = nullptr;
    while ((de = ::readdir(root)) != nullptr) {
      if (de->d_name[0] == '.')
        continue;
      const std::string p = std::string("/") + de->d_name + "/" + rel;
      struct stat st {};
      if (::stat(p.c_str(), &st) == 0)
        candidates.insert(candidates.begin(), p);
    }
    ::closedir(root);
  }
#endif
  return candidates;
}

void pkg_installer_teardown() {
#ifndef MAX_HOST_TEST
  if (g_appinst.module_id >= 0) {
    (void)sceKernelStopUnloadModule(g_appinst.module_id, 0, nullptr, 0, 0,
                                    nullptr);
  }
#endif
  g_appinst = AppInstApi{};
}
