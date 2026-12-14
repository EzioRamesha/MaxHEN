/* Copyright (C) 2026 MaxHEN
 *
 * Lightweight HTTP server (:9080) for Remote PKG Upload/Install and Web UI
 * customization from any phone or PC browser on the local network.
 */
#include "remote_pkg_http.hpp"

#include "daemon_gdrive.hpp"
#include "daemon_klog.hpp"
#include "daemon_mem_scan.hpp"
#include "daemon_ntfs.hpp"
#include "game_profiles.hpp"
#include "daemon_ops.hpp"
#include "elfldr_remote.h"
#include "globalconf.hpp"
#include "miniz.h"
#include "max_cjson.hpp"
#include "daemon_pkg_installer.hpp"
#include "plugin_manager_runtime.hpp"
#include "plugin_ui_bridge_server.hpp"
#include "remote_audio.hpp"
#include "save_data_store.hpp"
#include "sprx_plugin_manager_runtime.hpp"
#include "webui_qr.hpp"

#include <max/fps_sample.h>
#include <max/ipc_client.hpp>
#include <max/log.h>
#include <max/net.h>
#include <max/notify.h>
#include <max/settings.hpp>
#include <max/version.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <netdb.h>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern "C" int sceKernelGetCpuTemperature(int *cputemp);
extern "C" int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);
extern "C" int sceUserServiceGetForegroundUser(int *userId);
struct WebUiLncAppParam {
  uint32_t sz;
  int user_id;
  uint32_t app_opt;
  uint64_t crash_report;
  uint32_t check_flag;
};
extern "C" int sceLncUtilLaunchApp(const char *tid, const char *argv[],
                                   WebUiLncAppParam *param);

int launch_app_by_tid(const char *tid) {
  int uid = 0;
  if (sceUserServiceGetForegroundUser(&uid) != 0)
    return -1;
  WebUiLncAppParam param{sizeof(WebUiLncAppParam), uid, 0, 0, 0};
  return sceLncUtilLaunchApp(tid, nullptr, &param);
}

namespace max::daemon::remote_pkg_http {
namespace {

constexpr const char *kPkgStageDir = "/data/MaxHEN/pkgs";
constexpr size_t kIoBufBytes = 2 * 1024 * 1024;
constexpr size_t kCopyBufBytes = 4 * 1024 * 1024;
constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr size_t kMaxApiBodyBytes = 1024 * 1024;
constexpr size_t kMaxTextEditBytes = 512 * 1024;
constexpr int kMaxActiveConns = 16;

std::atomic<bool> g_running{false};
std::atomic<int> g_listen_fd{-1};
std::atomic<int> g_active_conns{0};
std::time_t g_start_time = 0;
pthread_t g_thread{};
bool g_thread_started = false;

void tune_socket(int s) {
  int yes = 1;
  (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
  (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
  int buf_sz = static_cast<int>(kIoBufBytes);
  (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
  (void)setsockopt(s, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
  struct timeval tv {};
  tv.tv_sec = 30;
  tv.tv_usec = 0;
  (void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

#if !defined(MAX_HOST_TEST)
__asm__(
    ".pushsection .rodata\n"
    ".balign 16\n"
    ".global max_web_studio_html_start\n"
    "max_web_studio_html_start:\n"
    ".incbin \"" MAX_WEB_STUDIO_HTML "\"\n"
    ".global max_web_studio_html_end\n"
    "max_web_studio_html_end:\n"
    ".byte 0\n"
    ".popsection\n");
extern "C" {
extern const char max_web_studio_html_start[];
extern const char max_web_studio_html_end[];
}
#else
static const char max_web_studio_html_start[] = "<html></html>";
static const char max_web_studio_html_end[] = "";
#endif

void send_response(int fd, int status, const char *status_text,
                   const char *content_type, const char *body, size_t len) {
  char hdr[512];
  const int n = std::snprintf(
      hdr, sizeof(hdr),
      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
      "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
      status, status_text, content_type, len);
  if (n > 0) {
    (void)send(fd, hdr, static_cast<size_t>(n), 0);
  }
  size_t off = 0;
  while (off < len) {
    const ssize_t w = send(fd, body + off, len - off, 0);
    if (w <= 0)
      break;
    off += static_cast<size_t>(w);
  }
}

void send_json(int fd, int status, const std::string &json) {
  send_response(fd, status, status == 200 ? "OK" : "Bad Request",
                "application/json", json.data(), json.size());
}

std::string json_escape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out += "\\n";
    } else if (static_cast<unsigned char>(c) >= 0x20) {
      out.push_back(c);
    }
  }
  return out;
}

std::string url_encode(std::string_view s) {
  std::string out;
  out.reserve(s.size() * 2);
  char hex[4]{};
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
      out.push_back(static_cast<char>(c));
    } else {
      std::snprintf(hex, sizeof(hex), "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

std::string url_decode(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() &&
        std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
      char hex[3] = {s[i + 1], s[i + 2], '\0'};
      out.push_back(static_cast<char>(std::strtol(hex, nullptr, 16)));
      i += 2;
    } else if (s[i] == '+') {
      out.push_back(' ');
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::string query_param(std::string_view query, std::string_view key) {
  size_t pos = 0;
  while (pos < query.size()) {
    const size_t amp = query.find('&', pos);
    const std::string_view pair =
        query.substr(pos, amp == std::string_view::npos ? query.size() - pos
                                                        : amp - pos);
    const size_t eq = pair.find('=');
    if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
      return url_decode(pair.substr(eq + 1));
    }
    if (amp == std::string_view::npos)
      break;
    pos = amp + 1;
  }
  return {};
}

std::string sanitize_file_name(std::string raw) {
  const size_t slash = raw.find_last_of("/\\");
  if (slash != std::string::npos)
    raw = raw.substr(slash + 1);
  std::string out;
  for (char c : raw) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' ||
        c == '_' || c == ' ') {
      out.push_back(c);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty() || out == "." || out == "..")
    out = "upload.bin";
  return out;
}

std::string sanitize_pkg_name(std::string raw) {
  std::string out = sanitize_file_name(std::move(raw));
  if (out.size() < 5 || out.substr(out.size() - 4) != ".pkg") {
    out += ".pkg";
  }
  return out;
}

bool is_valid_tid(std::string_view tid) {
  if (tid.size() != 9)
    return false;
  for (unsigned char c : tid) {
    if (!std::isalnum(c))
      return false;
  }
  return true;
}

bool is_safe_segment(std::string_view s) {
  return !s.empty() && s != "." && s != ".." &&
         s.find('/') == std::string_view::npos &&
         s.find('\\') == std::string_view::npos &&
         s.find("..") == std::string_view::npos;
}

bool is_safe_abs_path(const std::string &p) {
  if (p.empty() || p.front() != '/' || p.size() >= 1024)
    return false;
  if (p.find("..") != std::string::npos) {
    size_t i = 0;
    while (i < p.size()) {
      const size_t sl = p.find('/', i);
      const std::string_view seg(
          p.data() + i, (sl == std::string::npos ? p.size() : sl) - i);
      if (seg == "." || seg == "..")
        return false;
      if (sl == std::string::npos)
        break;
      i = sl + 1;
    }
  }
  return true;
}

bool is_protected_root(const std::string &p) {
  return p == "/" || p == "/data" || p == "/user" || p == "/mnt" ||
         p == "/system" || p == "/system_ex" || p == "/dev";
}

bool path_exists(const std::string &p) {
  struct stat st {};
  return ::lstat(p.c_str(), &st) == 0;
}

bool is_same_or_subpath(const std::string &src, const std::string &dst) {
  if (src == dst)
    return true;
  if (src == "/")
    return true;
  return dst.size() > src.size() && dst.compare(0, src.size(), src) == 0 &&
         dst[src.size()] == '/';
}

uint64_t mono_ns() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

void get_fs_space(const std::string &p, uint64_t &free_b, uint64_t &total_b) {
  free_b = 0;
  total_b = 0;
  struct statvfs sv {};
  if (::statvfs(p.c_str(), &sv) == 0) {
    free_b = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    total_b = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
}

struct FsTaskItem {
  std::string from;
  std::string to;
};

struct FsTaskState {
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  bool active = false;
  std::atomic<bool> cancel{false};
  std::string op;
  bool overwrite = false;
  bool auto_install = false;
  std::vector<FsTaskItem> items;
  uint64_t total_bytes = 0;
  uint64_t done_bytes = 0;
  uint64_t total_files = 0;
  uint64_t done_files = 0;
  std::string current_file;
  std::string error;
  bool ok = true;
  uint64_t start_ns = 0;
};

FsTaskState g_fs_task;

void *fs_task_worker(void *);
void maybe_trigger_post_task_power();

bool start_fs_task(const std::string &op, bool overwrite,
                   std::vector<FsTaskItem> items, bool auto_install,
                   int &http_status, std::string &err_out) {
  pthread_mutex_lock(&g_fs_task.mu);
  if (g_fs_task.active) {
    pthread_mutex_unlock(&g_fs_task.mu);
    http_status = 409;
    err_out = "Another transfer is already running";
    return false;
  }
  g_fs_task.active = true;
  g_fs_task.cancel.store(false, std::memory_order_release);
  g_fs_task.op = op;
  g_fs_task.overwrite = overwrite;
  g_fs_task.auto_install = auto_install;
  g_fs_task.items = std::move(items);
  g_fs_task.total_bytes = 0;
  g_fs_task.done_bytes = 0;
  g_fs_task.total_files = 0;
  g_fs_task.done_files = 0;
  g_fs_task.current_file.clear();
  g_fs_task.error.clear();
  g_fs_task.ok = true;
  g_fs_task.start_ns = 0;
  pthread_mutex_unlock(&g_fs_task.mu);

  pthread_t wt{};
  if (pthread_create(&wt, nullptr, fs_task_worker, nullptr) != 0) {
    pthread_mutex_lock(&g_fs_task.mu);
    g_fs_task.active = false;
    pthread_mutex_unlock(&g_fs_task.mu);
    http_status = 500;
    err_out = "Failed to start worker";
    return false;
  }
  pthread_detach(wt);
  return true;
}

void fs_task_set_file(const std::string &name) {
  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.current_file = name;
  pthread_mutex_unlock(&g_fs_task.mu);
}

void fs_task_add_progress(uint64_t bytes, uint64_t files) {
  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.done_bytes += bytes;
  g_fs_task.done_files += files;
  pthread_mutex_unlock(&g_fs_task.mu);
}

void scan_size_recursive(const std::string &path, uint64_t &bytes,
                         uint64_t &files) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0)
    return;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(path.c_str());
    if (!d)
      return;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (std::strcmp(de->d_name, ".") == 0 ||
          std::strcmp(de->d_name, "..") == 0)
        continue;
      scan_size_recursive((path == "/" ? "/" : path + "/") + de->d_name, bytes,
                          files);
    }
    ::closedir(d);
    return;
  }
  bytes += static_cast<uint64_t>(st.st_size);
  files += 1;
}

bool write_all_fd(int fd, const void *buf, size_t len);

struct PipeRing {
  static constexpr int kSlots = 4;
  int in_fd = -1;
  bool track_task = false;
  std::vector<std::vector<char>> bufs;
  size_t len[kSlots] = {};
  int head = 0;
  int tail = 0;
  int count = 0;
  bool eof = false;
  bool read_err = false;
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t not_full = PTHREAD_COND_INITIALIZER;
  pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER;
};

void *copy_reader_thread(void *arg) {
  auto *r = static_cast<PipeRing *>(arg);
  off_t read_off = 0;
  for (;;) {
    pthread_mutex_lock(&r->mu);
    while (r->count == PipeRing::kSlots && !r->read_err &&
           !(r->track_task && g_fs_task.cancel.load(std::memory_order_acquire))) {
      pthread_cond_wait(&r->not_full, &r->mu);
    }
    if (r->read_err ||
        (r->track_task && g_fs_task.cancel.load(std::memory_order_acquire))) {
      r->eof = true;
      pthread_cond_signal(&r->not_empty);
      pthread_mutex_unlock(&r->mu);
      break;
    }
    const int slot = r->head;
    pthread_mutex_unlock(&r->mu);

    char *dst_buf = r->bufs[static_cast<size_t>(slot)].data();
    size_t got = 0;
    bool hit_eof = false;
    bool err = false;
    while (got < kCopyBufBytes) {
      if (r->track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        err = true;
        break;
      }
      const ssize_t n =
          ::read(r->in_fd, dst_buf + got, kCopyBufBytes - got);
      if (n == 0) {
        hit_eof = true;
        break;
      }
      if (n < 0) {
        if (errno == EINTR)
          continue;
        err = true;
        break;
      }
      got += static_cast<size_t>(n);
    }
    if (got > 0) {
      (void)posix_fadvise(r->in_fd, read_off, static_cast<off_t>(got),
                          POSIX_FADV_DONTNEED);
      read_off += static_cast<off_t>(got);
    }

    pthread_mutex_lock(&r->mu);
    if (got > 0) {
      r->len[slot] = got;
      r->head = (r->head + 1) % PipeRing::kSlots;
      r->count++;
    }
    if (err)
      r->read_err = true;
    if (hit_eof || err)
      r->eof = true;
    pthread_cond_signal(&r->not_empty);
    pthread_mutex_unlock(&r->mu);
    if (hit_eof || err)
      break;
  }
  return nullptr;
}

bool copy_file_buf(const std::string &src, const std::string &dst,
                   bool overwrite = true, bool track_task = false) {
  if (!overwrite && path_exists(dst))
    return false;
  const int in_fd = ::open(src.c_str(), O_RDONLY);
  if (in_fd < 0)
    return false;
  struct stat src_st {};
  const off_t src_size = (::fstat(in_fd, &src_st) == 0) ? src_st.st_size : 0;
  (void)posix_fadvise(in_fd, 0, 0, POSIX_FADV_SEQUENTIAL);

  const int out_fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0) {
    ::close(in_fd);
    return false;
  }
  if (src_size > 0)
    (void)posix_fallocate(out_fd, 0, src_size);

  if (track_task) {
    const size_t sl = src.find_last_of('/');
    fs_task_set_file(sl == std::string::npos ? src : src.substr(sl + 1));
  }

  bool ok = true;
  if (src_size < static_cast<off_t>(kCopyBufBytes)) {
    std::vector<char> buf(
        src_size > 0 ? static_cast<size_t>(src_size) : 65536);
    for (;;) {
      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        break;
      }
      const ssize_t n = ::read(in_fd, buf.data(), buf.size());
      if (n == 0)
        break;
      if (n < 0) {
        if (errno == EINTR)
          continue;
        ok = false;
        break;
      }
      if (!write_all_fd(out_fd, buf.data(), static_cast<size_t>(n))) {
        ok = false;
        break;
      }
      if (track_task)
        fs_task_add_progress(static_cast<uint64_t>(n), 0);
    }
  } else {
    constexpr off_t kSyncWindowBytes = 256 * 1024 * 1024;
    PipeRing ring;
    ring.in_fd = in_fd;
    ring.track_task = track_task;
    ring.bufs.resize(PipeRing::kSlots);
    for (int i = 0; i < PipeRing::kSlots; ++i)
      ring.bufs[static_cast<size_t>(i)].resize(kCopyBufBytes);

    pthread_t rt{};
    if (pthread_create(&rt, nullptr, copy_reader_thread, &ring) != 0) {
      ::close(out_fd);
      ::close(in_fd);
      (void)::unlink(dst.c_str());
      return false;
    }

    off_t sync_off = 0;
    off_t since_sync = 0;
    for (;;) {
      pthread_mutex_lock(&ring.mu);
      while (ring.count == 0 && !ring.eof)
        pthread_cond_wait(&ring.not_empty, &ring.mu);
      if (ring.count == 0 && ring.eof) {
        if (ring.read_err)
          ok = false;
        pthread_mutex_unlock(&ring.mu);
        break;
      }
      const int slot = ring.tail;
      const size_t n = ring.len[slot];
      pthread_mutex_unlock(&ring.mu);

      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        pthread_mutex_lock(&ring.mu);
        ring.read_err = true;
        pthread_cond_signal(&ring.not_full);
        pthread_mutex_unlock(&ring.mu);
        break;
      }

      if (!write_all_fd(out_fd, ring.bufs[static_cast<size_t>(slot)].data(),
                        n)) {
        ok = false;
        pthread_mutex_lock(&ring.mu);
        ring.read_err = true;
        pthread_cond_signal(&ring.not_full);
        pthread_mutex_unlock(&ring.mu);
        break;
      }

      pthread_mutex_lock(&ring.mu);
      ring.tail = (ring.tail + 1) % PipeRing::kSlots;
      ring.count--;
      pthread_cond_signal(&ring.not_full);
      pthread_mutex_unlock(&ring.mu);

      if (track_task)
        fs_task_add_progress(static_cast<uint64_t>(n), 0);

      since_sync += static_cast<off_t>(n);
      if (since_sync >= kSyncWindowBytes) {
        (void)posix_fadvise(out_fd, sync_off, since_sync, POSIX_FADV_DONTNEED);
        sync_off += since_sync;
        since_sync = 0;
      }
    }
    pthread_join(rt, nullptr);
    if (ok && since_sync > 0) {
#if defined(__ORBIS__) || defined(PS4)
      (void)fsync(out_fd);
#else
      (void)fdatasync(out_fd);
#endif
      (void)posix_fadvise(out_fd, sync_off, since_sync, POSIX_FADV_DONTNEED);
    }
  }

  ::close(out_fd);
  ::close(in_fd);
  if (!ok) {
    (void)::unlink(dst.c_str());
  } else if (track_task) {
    fs_task_add_progress(0, 1);
  }
  return ok;
}

bool copy_recursive(const std::string &src, const std::string &dst,
                    bool overwrite = true, bool track_task = false) {
  if (is_same_or_subpath(src, dst))
    return false;
  struct stat st {};
  if (::lstat(src.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    (void)::mkdir(dst.c_str(), 0777);
    DIR *d = ::opendir(src.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        break;
      }
      if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
        continue;
      const std::string sp = (src == "/" ? "/" : src + "/") + de->d_name;
      const std::string dp = (dst == "/" ? "/" : dst + "/") + de->d_name;
      if (!copy_recursive(sp, dp, overwrite, track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok;
  }
  return copy_file_buf(src, dst, overwrite, track_task);
}

bool remove_recursive(const std::string &path, bool track_task = false) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(path.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
        ok = false;
        break;
      }
      if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
        continue;
      if (!remove_recursive((path == "/" ? "/" : path + "/") + de->d_name,
                            track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok && (::rmdir(path.c_str()) == 0);
  }
  if (track_task) {
    const size_t sl = path.find_last_of('/');
    fs_task_set_file(sl == std::string::npos ? path : path.substr(sl + 1));
  }
  const bool ok = (::unlink(path.c_str()) == 0);
  if (ok && track_task)
    fs_task_add_progress(static_cast<uint64_t>(st.st_size), 1);
  return ok;
}

bool unzip_archive(const std::string &zip_path_in, const std::string &dest_dir,
                   int &out_files, std::string &err, bool track_task = false);
bool zip_create_archive(const std::string &src, const std::string &dst_zip,
                        std::string &err, bool track_task = false);
bool download_http_pkg(const std::string &url, const std::string &dest_path,
                       std::string &err_out, bool track_task = false);

void *fs_task_worker(void *) {
  pthread_mutex_lock(&g_fs_task.mu);
  const std::string op = g_fs_task.op;
  const bool overwrite = g_fs_task.overwrite;
  const bool auto_install = g_fs_task.auto_install;
  const std::vector<FsTaskItem> items = g_fs_task.items;
  pthread_mutex_unlock(&g_fs_task.mu);

  uint64_t tot_b = 0, tot_f = 0;
  if (op == "copy" || op == "move" || op == "delete" || op == "zip") {
    for (const auto &it : items)
      scan_size_recursive(it.from, tot_b, tot_f);
  }

  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.total_bytes = tot_b;
  g_fs_task.total_files = tot_f;
  g_fs_task.start_ns = mono_ns();
  pthread_mutex_unlock(&g_fs_task.mu);

  bool ok = true;
  std::string err;
  for (const auto &it : items) {
    if (g_fs_task.cancel.load(std::memory_order_acquire)) {
      ok = false;
      err = "Cancelled";
      break;
    }
    if (op == "delete") {
      if (!remove_recursive(it.from, true)) {
        ok = false;
        err = "Delete failed: " + it.from;
        break;
      }
    } else if (op == "copy") {
      if (!copy_recursive(it.from, it.to, overwrite, true)) {
        ok = false;
        err = g_fs_task.cancel.load(std::memory_order_acquire)
                  ? "Cancelled"
                  : ("Copy failed: " + it.from);
        break;
      }
    } else if (op == "move") {
      if (!overwrite && path_exists(it.to)) {
        ok = false;
        err = "Destination exists: " + it.to;
        break;
      }
      if (it.from == it.to)
        continue;
      std::string bak;
      if (overwrite && path_exists(it.to)) {
        bak = it.to + ".maxbak";
        (void)remove_recursive(bak, false);
        if (::rename(it.to.c_str(), bak.c_str()) != 0) {
          ok = false;
          err = "Failed to stage existing destination: " + it.to;
          break;
        }
      }
      bool moved = false;
      if (::rename(it.from.c_str(), it.to.c_str()) == 0) {
        uint64_t b = 0, f = 0;
        scan_size_recursive(it.to, b, f);
        fs_task_add_progress(b, f);
        moved = true;
      } else if (errno == EXDEV) {
        if (copy_recursive(it.from, it.to, overwrite, true) &&
            remove_recursive(it.from, false)) {
          moved = true;
        }
      }
      if (moved) {
        if (!bak.empty())
          (void)remove_recursive(bak, false);
      } else {
        if (!bak.empty()) {
          (void)remove_recursive(it.to, false);
          (void)::rename(bak.c_str(), it.to.c_str());
        }
        ok = false;
        err = g_fs_task.cancel.load(std::memory_order_acquire)
                  ? "Cancelled"
                  : ("Move failed: " + it.from);
        break;
      }
    } else if (op == "unzip") {
      int cnt = 0;
      if (!unzip_archive(it.from, it.to, cnt, err, true)) {
        ok = false;
        break;
      }
    } else if (op == "zip") {
      if (!zip_create_archive(it.from, it.to, err, true)) {
        ok = false;
        break;
      }
    } else if (op == "url_dl") {
      fs_task_set_file(it.to);
      if (!download_http_pkg(it.from, it.to, err, true)) {
        ok = false;
        break;
      }
      fs_task_add_progress(0, 1);
      if (auto_install)
        (void)max::daemon::install_pkg({it.to, {}, 0, false});
    }
  }

  pthread_mutex_lock(&g_fs_task.mu);
  g_fs_task.ok = ok;
  g_fs_task.error = err;
  g_fs_task.active = false;
  pthread_mutex_unlock(&g_fs_task.mu);
  maybe_trigger_post_task_power();
  return nullptr;
}

std::atomic<int> g_post_task_power{0}; // 0=none, 1=rest_mode, 2=shutdown

void maybe_trigger_post_task_power() {
  const int mode = g_post_task_power.exchange(0, std::memory_order_acq_rel);
  if (mode <= 0)
    return;
  max_notify(1, "MaxHEN: Task complete — %s in 5s",
             mode == 1 ? "entering Rest Mode" : "shutting down");
  ::sleep(5);
  using PowerFn = int (*)(void);
  const char *sym = (mode == 1) ? "sceSystemServiceEnterSuspend" : "sceSystemServicePowerOff";
  PowerFn fn = reinterpret_cast<PowerFn>(::dlsym(RTLD_DEFAULT, sym));
  if (fn) {
    (void)fn();
  }
}

bool write_all_fd(int fd, const void *buf, size_t len) {
  const auto *p = static_cast<const unsigned char *>(buf);
  size_t off = 0;
  while (off < len) {
    const ssize_t n = ::write(fd, p + off, len - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (n == 0)
      return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

bool extract_json_string(std::string_view json, std::string_view key,
                         std::string &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  const size_t q1 = json.find('"', colon + 1);
  if (q1 == std::string_view::npos)
    return false;
  out.clear();
  for (size_t i = q1 + 1; i < json.size(); ++i) {
    const char c = json[i];
    if (c == '"')
      return true;
    if (c == '\\' && i + 1 < json.size()) {
      const char esc = json[++i];
      if (esc == 'n')
        out.push_back('\n');
      else if (esc == 'r')
        out.push_back('\r');
      else if (esc == 't')
        out.push_back('\t');
      else
        out.push_back(esc);
    } else {
      out.push_back(c);
    }
  }
  return false;
}

bool extract_json_bool(std::string_view json, std::string_view key, bool &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  const std::string_view rest = json.substr(colon + 1);
  const size_t t = rest.find("true");
  const size_t f = rest.find("false");
  const size_t comma = rest.find_first_of(",}");
  if (t != std::string_view::npos && (comma == std::string_view::npos || t < comma)) {
    out = true;
    return true;
  }
  if (f != std::string_view::npos && (comma == std::string_view::npos || f < comma)) {
    out = false;
    return true;
  }
  return false;
}

bool extract_json_int(std::string_view json, std::string_view key, int &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  char *end = nullptr;
  const long v = std::strtol(json.data() + colon + 1, &end, 10);
  if (end == json.data() + colon + 1)
    return false;
  out = static_cast<int>(v);
  return true;
}

bool extract_json_u64(std::string_view json, std::string_view key, uint64_t &out) {
  const std::string pat = "\"" + std::string(key) + "\"";
  const size_t p = json.find(pat);
  if (p == std::string_view::npos)
    return false;
  const size_t colon = json.find(':', p + pat.size());
  if (colon == std::string_view::npos)
    return false;
  char *end = nullptr;
  const unsigned long long v = std::strtoull(json.data() + colon + 1, &end, 10);
  if (end == json.data() + colon + 1)
    return false;
  out = static_cast<uint64_t>(v);
  return true;
}

struct PkgStreamReq {
  uint64_t id = 0;
  uint64_t offset = 0;
  uint64_t length = 0;
  bool done = false;
  std::string data;
};

struct PkgStreamSession {
  std::string id;
  std::string name;
  uint64_t size = 0;
  bool active = true;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<uint64_t> pending_q;
  std::unordered_map<uint64_t, std::shared_ptr<PkgStreamReq>> reqs;
  uint64_t next_req_id = 1;
  std::time_t last_activity = 0;
};

std::mutex g_pkg_streams_mu;
std::unordered_map<std::string, std::shared_ptr<PkgStreamSession>> g_pkg_streams;
std::atomic<uint64_t> g_pkg_stream_seq{1};

std::shared_ptr<PkgStreamSession> find_pkg_stream(const std::string &id) {
  std::lock_guard<std::mutex> lk(g_pkg_streams_mu);
  auto it = g_pkg_streams.find(id);
  return (it == g_pkg_streams.end()) ? nullptr : it->second;
}

bool download_http_pkg(const std::string &url, const std::string &dest_path,
                       std::string &err_out, bool track_task) {
  if (url.rfind("http://", 0) != 0) {
    err_out = "Only http:// local network URLs are supported";
    return false;
  }
  const std::string_view rest = std::string_view(url).substr(7);
  const size_t slash = rest.find('/');
  const std::string_view hostport =
      slash == std::string_view::npos ? rest : rest.substr(0, slash);
  const std::string req_path =
      slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
  const size_t colon = hostport.find(':');
  const std::string host(
      colon == std::string_view::npos ? hostport : hostport.substr(0, colon));
  const std::string port(
      colon == std::string_view::npos ? "80" : hostport.substr(colon + 1));

  struct addrinfo hints {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
    err_out = "DNS/host lookup failed";
    return false;
  }
  const int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (s < 0 || connect(s, res->ai_addr, res->ai_addrlen) != 0) {
    if (s >= 0)
      close(s);
    freeaddrinfo(res);
    err_out = "Connection failed";
    return false;
  }
  freeaddrinfo(res);

  char req[1024];
  const int rn = std::snprintf(
      req, sizeof(req),
      "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
      req_path.c_str(), host.c_str());
  if (rn <= 0 || static_cast<size_t>(rn) >= sizeof(req) ||
      send(s, req, static_cast<size_t>(rn), 0) != rn) {
    close(s);
    err_out = "Send failed";
    return false;
  }

  std::vector<char> buf(kIoBufBytes);
  std::string hdr;
  ssize_t first_n = 0;
  size_t body_start = std::string::npos;
  while (hdr.size() < kMaxHeaderBytes) {
    first_n = recv(s, buf.data(), 4096, 0);
    if (first_n <= 0)
      break;
    hdr.append(buf.data(), static_cast<size_t>(first_n));
    body_start = hdr.find("\r\n\r\n");
    if (body_start != std::string::npos)
      break;
  }
  if (body_start == std::string::npos) {
    close(s);
    err_out = "Invalid HTTP response";
    return false;
  }
  const size_t sp = hdr.find(' ');
  const int http_status =
      sp != std::string::npos ? std::atoi(hdr.c_str() + sp + 1) : 0;
  if (http_status != 200 && http_status != 206) {
    close(s);
    err_out = "HTTP status " + std::to_string(http_status);
    return false;
  }
  const size_t body_off = body_start + 4;
  if (track_task) {
    uint64_t cl = 0;
    size_t cl_pos = hdr.find("Content-Length:");
    if (cl_pos == std::string::npos)
      cl_pos = hdr.find("content-length:");
    if (cl_pos != std::string::npos)
      cl = std::strtoull(hdr.c_str() + cl_pos + 15, nullptr, 10);
    pthread_mutex_lock(&g_fs_task.mu);
    g_fs_task.total_bytes = cl;
    g_fs_task.total_files = 1;
    pthread_mutex_unlock(&g_fs_task.mu);
  }
  (void)mkdir(kPkgStageDir, 0777);
  const int fd =
      ::open(dest_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0) {
    close(s);
    err_out = "Failed to open destination file";
    return false;
  }
  bool ok = true;
  if (hdr.size() > body_off) {
    const size_t init_len = hdr.size() - body_off;
    ok = write_all_fd(fd, hdr.data() + body_off, init_len);
    if (ok && track_task)
      fs_task_add_progress(static_cast<uint64_t>(init_len), 0);
  }
  while (ok) {
    if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
      ok = false;
      err_out = "Cancelled";
      break;
    }
    const ssize_t n = recv(s, buf.data(), buf.size(), 0);
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    ok = write_all_fd(fd, buf.data(), static_cast<size_t>(n));
    if (ok && track_task)
      fs_task_add_progress(static_cast<uint64_t>(n), 0);
  }
  close(fd);
  close(s);
  if (!ok) {
    (void)::unlink(dest_path.c_str());
    err_out = "Download write failed";
  }
  return ok;
}

bool is_port_open_local(uint16_t port) {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0)
    return false;
  int flags = fcntl(s, F_GETFL, 0);
  if (flags >= 0)
    (void)fcntl(s, F_SETFL, flags | O_NONBLOCK);
  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const int rc = connect(s, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
  bool ok = (rc == 0);
  if (!ok && rc < 0 && errno == EINPROGRESS) {
    struct pollfd pfd {s, POLLOUT, 0};
    if (poll(&pfd, 1, 25) > 0 && (pfd.revents & POLLOUT)) {
      int soerr = 0;
      socklen_t sl = sizeof(soerr);
      if (getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl) == 0 && soerr == 0)
        ok = true;
    }
  }
  close(s);
  return ok;
}

void handle_info(int fd) {
  struct statvfs sv {};
  uint64_t disk_free = 0;
  uint64_t disk_total = 0;
  if (statvfs("/data", &sv) == 0) {
    disk_free = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    disk_total = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
  uint64_t user_free = 0, user_total = 0, usb_free = 0, usb_total = 0;
  if (statvfs("/user", &sv) == 0) {
    user_free = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    user_total = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
  struct stat st_usb {}, st_mnt {};
  if (::stat("/mnt/usb0", &st_usb) == 0 && ::stat("/mnt", &st_mnt) == 0 &&
      st_usb.st_dev != st_mnt.st_dev && statvfs("/mnt/usb0", &sv) == 0) {
    usb_free = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    usb_total = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
  const max::Settings cfg = g_settings.snapshot();
  std::string json = "{";
  json += "\"ok\":true,\"version\":\"" + json_escape(MAXHEN_VERSION) +
          "\",";
  json += "\"fw\":\"PS5\",";
  json += "\"uptimeSec\":" + std::to_string(g_start_time > 0 ? static_cast<long long>(std::time(nullptr) - g_start_time) : 0LL) + ",";
  json += "\"daemonPid\":" + std::to_string(static_cast<long long>(::getpid())) + ",";
  json += "\"diskFree\":" + std::to_string(disk_free) + ",";
  json += "\"diskTotal\":" + std::to_string(disk_total) + ",";
  json += "\"userFree\":" + std::to_string(user_free) + ",";
  json += "\"userTotal\":" + std::to_string(user_total) + ",";
  json += "\"usbFree\":" + std::to_string(usb_free) + ",";
  json += "\"usbTotal\":" + std::to_string(usb_total) + ",";
  json += std::string("\"shelluiConnected\":") +
          (plugin_ui_bridge::is_client_connected() ? "true" : "false") + ",";
  std::string gtid;
  int gappid = 0;
  const bool has_game = get_running_app_tid(gtid, gappid);
  const int gpid = has_game ? get_game_pid() : -1;
  MaxFpsSample fps_s{};
  const bool fps_ok = (max_fps_read(&fps_s) == 0 && fps_s.valid != 0);
  json += "\"gameTid\":\"" + json_escape(gtid) + "\",";
  json += "\"gamePid\":" + std::to_string(gpid) + ",";
  json += "\"fpsValid\":" + std::string(fps_ok ? "true" : "false") + ",";
  json += "\"fps\":" + std::to_string(fps_ok ? static_cast<int>(fps_s.fps + 0.5f) : 0) + ",";
  int cpu_t = 0, soc_t = 0;
  (void)sceKernelGetCpuTemperature(&cpu_t);
  (void)sceKernelGetSocSensorTemperature(0, &soc_t);
  json += "\"cpuTemp\":" + std::to_string(cpu_t) + ",";
  json += "\"socTemp\":" + std::to_string(soc_t) + ",";
  const bool low_space = (disk_total > 0 && disk_free < 5ULL * 1024ULL * 1024ULL * 1024ULL);
  const bool thermal_warn = (cpu_t >= 80 || soc_t >= 80);
  if (cpu_t >= 82) {
    static std::atomic<int64_t> g_last_therm_toast{0};
    const int64_t now_s = static_cast<int64_t>(std::time(nullptr));
    if (now_s - g_last_therm_toast.load(std::memory_order_relaxed) >= 300) {
      g_last_therm_toast.store(now_s, std::memory_order_relaxed);
      max_notify(1, "Thermal Guard: CPU %dC! Consider boosting fan.", cpu_t);
    }
  }
  json += std::string("\"lowSpaceWarn\":") + (low_space ? "true" : "false") + ",";
  json += std::string("\"thermalWarn\":") + (thermal_warn ? "true" : "false") + ",";
  json += std::string("\"unmountDeadlock\":") +
          (max::daemon::klog::unmount_deadlock_active() ? "true" : "false") + ",";
  json += "\"unmountDeadlockTid\":\"" +
          json_escape(max::daemon::klog::unmount_deadlock_tid()) + "\",";
  json += "\"lastCrashReason\":\"" +
          json_escape(max::daemon::klog::last_crash_reason()) + "\",";
  json += "\"lastCrashTs\":" +
          std::to_string(static_cast<long long>(max::daemon::klog::last_crash_ts())) + ",";
  json += std::string("\"autoPoweroffOnFreeze\":") +
          (get_auto_poweroff_on_freeze() ? "true" : "false") + ",";
  json += "\"ps4mountActive\":" + std::string(is_port_open_local(8770) ? "true" : "false") + ",";
  json += "\"pldMgrActive\":" + std::string(is_port_open_local(8084) ? "true" : "false") + ",";
  json += "\"cheatRunnerActive\":" + std::string(is_port_open_local(9999) ? "true" : "false") + ",";
  json += "\"cfg\":{";
  json += "\"enable_fan_speed\":" +
          std::string(cfg.enable_fan_speed ? "true" : "false") + ",";
  json += "\"fan_threshold\":" + std::to_string(cfg.fan_threshold) + ",";
  json += "\"fan_curve_enabled\":" +
          std::string(cfg.fan_curve_enabled ? "true" : "false") + ",";
  json += "\"fan_curve\":\"" + json_escape(cfg.fan_curve.data()) + "\",";
  json += "\"klog_server_enabled\":" +
          std::string(cfg.klog_server_enabled ? "true" : "false") + ",";
  json += "\"quick_menu_shortcut_opt\":" +
          std::to_string(cfg.quick_menu_shortcut_opt) + ",";
  json +=
      "\"force_120hz\":" + std::string(cfg.force_120hz ? "true" : "false") + ",";
  json +=
      "\"unlock_hfr_vrr\":" + std::string(cfg.unlock_hfr_vrr ? "true" : "false") + ",";
  json += "\"display_tids\":" +
          std::string(cfg.display_tids ? "true" : "false") + ",";
  json += "\"overlay_enabled\":" +
          std::string(cfg.overlay_enabled ? "true" : "false") + ",";
  json += "\"overlay_offset_x\":" + std::to_string(cfg.overlay_offset_x) + ",";
  json += "\"overlay_offset_y\":" + std::to_string(cfg.overlay_offset_y) + ",";
  json += "\"overlay_fps\":" + std::string(cfg.overlay_fps ? "true" : "false") + ",";
  json += "\"overlay_cpu\":" + std::string(cfg.overlay_cpu ? "true" : "false") + ",";
  json += "\"overlay_gpu\":" + std::string(cfg.overlay_gpu ? "true" : "false") + ",";
  json += "\"overlay_ram\":" + std::string(cfg.overlay_ram ? "true" : "false") + ",";
  json += "\"overlay_fan\":" + std::string(cfg.overlay_fan ? "true" : "false") + ",";
  json += "\"overlay_ip\":" + std::string(cfg.overlay_ip ? "true" : "false") + ",";
  json += "\"overlay_uptime\":" + std::string(cfg.overlay_uptime ? "true" : "false") + ",";
  json += "\"overlay_fahrenheit\":" + std::string(cfg.overlay_fahrenheit ? "true" : "false") + ",";
  json += "\"overlay_background\":" + std::string(cfg.overlay_background ? "true" : "false") + ",";
  json += "\"overlay_font_size\":" + std::to_string(cfg.overlay_font_size) + ",";
  json += "\"overlay_pos\":" + std::to_string(cfg.overlay_pos) + ",";
  json += "\"overlay_align\":" + std::to_string(cfg.overlay_align) + ",";
  json += "\"overlay_label_r\":" + std::to_string(cfg.overlay_label_r) + ",";
  json += "\"overlay_label_g\":" + std::to_string(cfg.overlay_label_g) + ",";
  json += "\"overlay_label_b\":" + std::to_string(cfg.overlay_label_b) + ",";
  json += "\"overlay_value_r\":" + std::to_string(cfg.overlay_value_r) + ",";
  json += "\"overlay_value_g\":" + std::to_string(cfg.overlay_value_g) + ",";
  json += "\"overlay_value_b\":" + std::to_string(cfg.overlay_value_b) + ",";
  json += "\"overlay_bg_r\":" + std::to_string(cfg.overlay_bg_r) + ",";
  json += "\"overlay_bg_g\":" + std::to_string(cfg.overlay_bg_g) + ",";
  json += "\"overlay_bg_b\":" + std::to_string(cfg.overlay_bg_b) + ",";
  json += "\"overlay_bg_a\":" + std::to_string(cfg.overlay_bg_a) + ",";
  json += "\"pkg_delete_after\":" + std::string(cfg.pkg_delete_after ? "true" : "false") + ",";
  json += "\"disc_close_player\":" + std::string(cfg.disc_close_player ? "true" : "false") + ",";
  json += "\"disc_eject\":" + std::string(cfg.disc_eject ? "true" : "false") + ",";
  json += "\"ntp_auto_sync\":" + std::string(cfg.ntp_auto_sync ? "true" : "false") + ",";
  json += "\"svc_binsrv\":" + std::string(cfg.svc_binsrv ? "true" : "false") + ",";
  json += "\"svc_ftpsrv\":" + std::string(cfg.svc_ftpsrv ? "true" : "false") + ",";
  json += "\"svc_shsrv\":" + std::string(cfg.svc_shsrv ? "true" : "false") + ",";
  json += "\"svc_gdbsrv\":" + std::string(cfg.svc_gdbsrv ? "true" : "false") + ",";
  json += "\"svc_rpcsrv\":" + std::string(cfg.svc_rpcsrv ? "true" : "false") + ",";
  json += "\"app_jailbreak_enabled\":" +
          std::string(cfg.app_jailbreak_enabled ? "true" : "false");
  json += "},\"pkgs\":[";

  (void)mkdir(kPkgStageDir, 0777);
  DIR *dir = opendir(kPkgStageDir);
  bool first = true;
  if (dir) {
    struct dirent *de = nullptr;
    while ((de = readdir(dir)) != nullptr) {
      const std::string name = de->d_name;
      if (name.size() < 5 || name == "." || name == "..")
        continue;
      const size_t ext_off = name.size() - 4;
      if (std::tolower(static_cast<unsigned char>(name[ext_off])) != '.' ||
          std::tolower(static_cast<unsigned char>(name[ext_off + 1])) != 'p' ||
          std::tolower(static_cast<unsigned char>(name[ext_off + 2])) != 'k' ||
          std::tolower(static_cast<unsigned char>(name[ext_off + 3])) != 'g')
        continue;
      const std::string full = std::string(kPkgStageDir) + "/" + name;
      struct stat st {};
      if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        continue;
      if (!first)
        json += ",";
      first = false;
      json += "{\"name\":\"" + json_escape(name) + "\",\"path\":\"" +
              json_escape(full) + "\",\"size\":" +
              std::to_string(static_cast<uint64_t>(st.st_size)) + "}";
    }
    closedir(dir);
  }
  json += "]}";
  send_json(fd, 200, json);
}

// Compact self-contained SHA-256 for verifying large PKGs/files on PS5.
struct Sha256 {
  uint32_t s[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  uint64_t total = 0;
  uint8_t buf[64] = {};
  size_t len = 0;

  static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

  void block(const uint8_t *p) {
    static constexpr uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) |
             (uint32_t(p[i * 4 + 2]) << 8) | uint32_t(p[i * 4 + 3]);
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4], f = s[5], g = s[6], h = s[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = h + S1 + ch + K[i] + w[i];
      const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = S0 + maj;
      h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s[0] += a; s[1] += b; s[2] += c; s[3] += d;
    s[4] += e; s[5] += f; s[6] += g; s[7] += h;
  }

  void update(const uint8_t *data, size_t n) {
    total += n;
    while (n > 0) {
      const size_t take = std::min(n, 64 - len);
      std::memcpy(buf + len, data, take);
      len += take;
      data += take;
      n -= take;
      if (len == 64) {
        block(buf);
        len = 0;
      }
    }
  }

  std::string finish() {
    const uint64_t bits = total * 8;
    const uint8_t pad = 0x80;
    update(&pad, 1);
    const uint8_t zero = 0;
    while (len != 56)
      update(&zero, 1);
    uint8_t lbuf[8];
    for (int i = 0; i < 8; ++i)
      lbuf[i] = static_cast<uint8_t>(bits >> ((7 - i) * 8));
    update(lbuf, 8);
    char hex[65];
    for (int i = 0; i < 8; ++i)
      std::snprintf(hex + i * 8, 9, "%08x", s[i]);
    hex[64] = '\0';
    return std::string(hex);
  }
};

bool sha256_file_hex(const std::string &path, std::string &out_hex) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
  Sha256 ctx;
  std::vector<uint8_t> buf(kCopyBufBytes);
  off_t off = 0;
  for (;;) {
    const ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ::close(fd);
      return false;
    }
    ctx.update(buf.data(), static_cast<size_t>(n));
    (void)posix_fadvise(fd, off, static_cast<off_t>(n), POSIX_FADV_DONTNEED);
    off += static_cast<off_t>(n);
  }
  ::close(fd);
  out_hex = ctx.finish();
  return true;
}

void mkdirs_for_parent(const std::string &file_path) {
  for (size_t i = 1; i < file_path.size(); ++i) {
    if (file_path[i] == '/')
      (void)::mkdir(file_path.substr(0, i).c_str(), 0777);
  }
}

bool unzip_archive(const std::string &zip_path_in, const std::string &dest_dir,
                   int &out_files, std::string &err, bool track_task) {
  out_files = 0;
  mz_zip_archive za{};
  if (!mz_zip_reader_init_file(&za, zip_path_in.c_str(), 0)) {
    err = "Cannot open ZIP archive";
    return false;
  }
  (void)::mkdir(dest_dir.c_str(), 0777);
  const mz_uint num = mz_zip_reader_get_num_files(&za);
  if (track_task) {
    uint64_t tot_b = 0;
    for (mz_uint i = 0; i < num; ++i) {
      mz_zip_archive_file_stat st{};
      if (mz_zip_reader_file_stat(&za, i, &st) && !mz_zip_reader_is_file_a_directory(&za, i))
        tot_b += st.m_uncomp_size;
    }
    pthread_mutex_lock(&g_fs_task.mu);
    g_fs_task.total_bytes = tot_b;
    g_fs_task.total_files = num;
    pthread_mutex_unlock(&g_fs_task.mu);
  }
  bool ok = true;
  for (mz_uint i = 0; i < num; ++i) {
    if (track_task && g_fs_task.cancel.load(std::memory_order_acquire)) {
      err = "Cancelled";
      ok = false;
      break;
    }
    mz_zip_archive_file_stat st{};
    if (!mz_zip_reader_file_stat(&za, i, &st))
      continue;
    std::string rel = st.m_filename;
    while (!rel.empty() && rel.front() == '/')
      rel.erase(rel.begin());
    if (rel.empty() || rel.find("..") != std::string::npos)
      continue;
    const std::string full =
        (dest_dir == "/" ? "/" : dest_dir + "/") + rel;
    if (mz_zip_reader_is_file_a_directory(&za, i)) {
      mkdirs_for_parent(full + "/x");
      (void)::mkdir(full.c_str(), 0777);
      if (track_task)
        fs_task_add_progress(0, 1);
      continue;
    }
    if (track_task)
      fs_task_set_file(rel);
    mkdirs_for_parent(full);
    if (!mz_zip_reader_extract_to_file(&za, i, full.c_str(), 0)) {
      err = "Extract failed: " + rel;
      ok = false;
      break;
    }
    if (track_task)
      fs_task_add_progress(st.m_uncomp_size, 1);
    out_files++;
  }
  mz_zip_reader_end(&za);
  return ok;
}

bool zip_add_recursive(mz_zip_archive &za, const std::string &src,
                       const std::string &rel_base, bool track_task) {
  if (track_task && g_fs_task.cancel.load(std::memory_order_acquire))
    return false;
  struct stat st {};
  if (::lstat(src.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(src.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
        continue;
      const std::string sp = (src == "/" ? "/" : src + "/") + de->d_name;
      const std::string rp = rel_base.empty() ? de->d_name : (rel_base + "/" + de->d_name);
      if (!zip_add_recursive(za, sp, rp, track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok;
  }
  if (track_task)
    fs_task_set_file(rel_base);
  const bool ok = mz_zip_writer_add_file(&za, rel_base.c_str(), src.c_str(), nullptr, 0,
                                         MZ_DEFAULT_COMPRESSION) != 0;
  if (ok && track_task)
    fs_task_add_progress(static_cast<uint64_t>(st.st_size), 1);
  return ok;
}

bool zip_create_archive(const std::string &src, const std::string &dst_zip,
                        std::string &err, bool track_task) {
  mz_zip_archive za{};
  if (!mz_zip_writer_init_file(&za, dst_zip.c_str(), 0)) {
    err = "Cannot create ZIP file";
    return false;
  }
  const size_t sl = src.find_last_of('/');
  const std::string base = sl == std::string::npos ? src : src.substr(sl + 1);
  const bool ok = zip_add_recursive(za, src, base, track_task) &&
                  mz_zip_writer_finalize_archive(&za);
  mz_zip_writer_end(&za);
  if (!ok) {
    (void)::unlink(dst_zip.c_str());
    err = (track_task && g_fs_task.cancel.load(std::memory_order_acquire))
              ? "Cancelled"
              : "ZIP compression failed";
  }
  return ok;
}

void handle_fs_list(int fd, std::string dir_path) {
  if (dir_path.empty())
    dir_path = "/data";
  while (dir_path.size() > 1 && dir_path.back() == '/' &&
         !(dir_path.size() >= 3 && dir_path[dir_path.size() - 2] == ':'))
    dir_path.pop_back();

  struct RootMeta {
    std::string path;
    std::string label;
    uint64_t free_b;
    uint64_t total_b;
  };
  auto append_ntfs_roots = [&](std::vector<RootMeta> &rm) {
    for (const auto &nv : max::daemon::ntfs_mgr::list_volumes()) {
      rm.push_back({nv.id + ":/", "NTFS: " + nv.label, nv.free_bytes, nv.total_bytes});
    }
  };

  if (dir_path.rfind("ntfs", 0) == 0) {
    const size_t colon = dir_path.find(":/");
    if (colon != std::string::npos) {
      const std::string vol_id = dir_path.substr(0, colon);
      const std::string sub = dir_path.substr(colon + 1);
      std::vector<max::daemon::ntfs_mgr::NtfsEntry> nents;
      std::string nerr;
      if (!max::daemon::ntfs_mgr::list_dir(vol_id, sub, nents, nerr)) {
        send_json(fd, 404, "{\"ok\":false,\"message\":\"" + json_escape(nerr) + "\"}");
        return;
      }
      std::vector<RootMeta> rmetas;
      rmetas.push_back({"/data", "/data", 0, 0});
      rmetas.push_back({"/user", "/user", 0, 0});
      append_ntfs_roots(rmetas);
      uint64_t nf = 0, nt = 0;
      for (const auto &nv : max::daemon::ntfs_mgr::list_volumes()) {
        if (nv.id == vol_id) { nf = nv.free_bytes; nt = nv.total_bytes; break; }
      }
      std::string json = "{\"ok\":true,\"path\":\"" + json_escape(dir_path) +
                         "\",\"free_bytes\":" + std::to_string(nf) +
                         ",\"total_bytes\":" + std::to_string(nt) +
                         ",\"roots\":[";
      for (size_t i = 0; i < rmetas.size(); ++i) {
        if (i > 0) json += ",";
        json += "\"" + json_escape(rmetas[i].path) + "\"";
      }
      json += "],\"root_info\":[";
      for (size_t i = 0; i < rmetas.size(); ++i) {
        if (i > 0) json += ",";
        json += "{\"path\":\"" + json_escape(rmetas[i].path) +
                "\",\"label\":\"" + json_escape(rmetas[i].label) +
                "\",\"free_bytes\":" + std::to_string(rmetas[i].free_b) +
                ",\"total_bytes\":" + std::to_string(rmetas[i].total_b) + "}";
      }
      json += "],\"entries\":[";
      for (size_t i = 0; i < nents.size(); ++i) {
        if (i > 0) json += ",";
        json += "{\"name\":\"" + json_escape(nents[i].name) + "\",\"dir\":" +
                (nents[i].is_dir ? "true" : "false") +
                ",\"size\":" + std::to_string(nents[i].size) + "}";
      }
      json += "]}";
      send_json(fd, 200, json);
      return;
    }
  }

  if (!is_safe_abs_path(dir_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }

  DIR *d = ::opendir(dir_path.c_str());
  if (!d) {
    send_json(fd, 404, "{\"ok\":false,\"message\":\"Cannot open directory\"}");
    return;
  }

  struct FsItem {
    std::string name;
    bool is_dir;
    uint64_t size;
  };
  std::vector<FsItem> items;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string full =
        (dir_path == "/" ? "/" : dir_path + "/") + de->d_name;
    struct stat st {};
    bool is_dir = (de->d_type == DT_DIR);
    uint64_t sz = 0;
    if (::stat(full.c_str(), &st) == 0) {
      is_dir = S_ISDIR(st.st_mode);
      sz = is_dir ? 0 : static_cast<uint64_t>(st.st_size);
    }
    items.push_back({de->d_name, is_dir, sz});
  }
  ::closedir(d);

  std::sort(items.begin(), items.end(), [](const FsItem &a, const FsItem &b) {
    if (a.is_dir != b.is_dir)
      return a.is_dir > b.is_dir;
    return a.name < b.name;
  });

  uint64_t cur_free = 0, cur_total = 0;
  get_fs_space(dir_path, cur_free, cur_total);

  std::vector<RootMeta> rmetas;
  struct stat st_mnt {};
  const bool has_mnt = (::stat("/mnt", &st_mnt) == 0);
  auto add_root = [&](const std::string &rp, const std::string &lbl) {
    struct stat st {};
    if (::stat(rp.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      if (rp.rfind("/mnt/", 0) == 0 && has_mnt && st.st_dev == st_mnt.st_dev)
        return;
      uint64_t fb = 0, tb = 0;
      get_fs_space(rp, fb, tb);
      rmetas.push_back({rp, lbl, fb, tb});
    }
  };
  add_root("/", "/");
  add_root("/data", "/data");
  add_root("/data/MaxHEN", "MaxHEN");
  add_root("/user", "/user");
  for (int i = 0; i <= 7; ++i)
    add_root("/mnt/usb" + std::to_string(i), "USB" + std::to_string(i));
  for (int i = 0; i <= 3; ++i)
    add_root("/mnt/ext" + std::to_string(i), "EXT" + std::to_string(i));
  append_ntfs_roots(rmetas);

  std::string json = "{\"ok\":true,\"path\":\"" + json_escape(dir_path) +
                     "\",\"free_bytes\":" + std::to_string(cur_free) +
                     ",\"total_bytes\":" + std::to_string(cur_total) +
                     ",\"roots\":[";
  for (size_t i = 0; i < rmetas.size(); ++i) {
    if (i > 0)
      json += ",";
    json += "\"" + json_escape(rmetas[i].path) + "\"";
  }
  json += "],\"root_info\":[";
  for (size_t i = 0; i < rmetas.size(); ++i) {
    if (i > 0)
      json += ",";
    json += "{\"path\":\"" + json_escape(rmetas[i].path) +
            "\",\"label\":\"" + json_escape(rmetas[i].label) +
            "\",\"free_bytes\":" + std::to_string(rmetas[i].free_b) +
            ",\"total_bytes\":" + std::to_string(rmetas[i].total_b) + "}";
  }
  json += "],\"entries\":[";
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0)
      json += ",";
    json += "{\"name\":\"" + json_escape(items[i].name) + "\",\"dir\":" +
            (items[i].is_dir ? "true" : "false") +
            ",\"size\":" + std::to_string(items[i].size) + "}";
  }
  json += "]}";
  send_json(fd, 200, json);
}

const char *guess_mime(const std::string &p) {
  auto ends = [&](const char *ext) {
    const size_t el = std::strlen(ext);
    if (p.size() < el)
      return false;
    for (size_t i = 0; i < el; ++i) {
      if (std::tolower(static_cast<unsigned char>(p[p.size() - el + i])) != ext[i])
        return false;
    }
    return true;
  };
  if (ends(".png")) return "image/png";
  if (ends(".jpg") || ends(".jpeg")) return "image/jpeg";
  if (ends(".webp")) return "image/webp";
  if (ends(".gif")) return "image/gif";
  if (ends(".bmp")) return "image/bmp";
  if (ends(".svg")) return "image/svg+xml";
  if (ends(".ico")) return "image/x-icon";
  if (ends(".avif")) return "image/avif";
  if (ends(".mp4") || ends(".m4v")) return "video/mp4";
  if (ends(".webm")) return "video/webm";
  if (ends(".mkv")) return "video/x-matroska";
  if (ends(".mov")) return "video/quicktime";
  if (ends(".avi")) return "video/x-msvideo";
  if (ends(".ogv")) return "video/ogg";
  if (ends(".mp3")) return "audio/mpeg";
  if (ends(".wav")) return "audio/wav";
  if (ends(".ogg") || ends(".opus")) return "audio/ogg";
  if (ends(".flac")) return "audio/flac";
  if (ends(".m4a") || ends(".aac")) return "audio/mp4";
  if (ends(".pdf")) return "application/pdf";
  if (ends(".html") || ends(".htm")) return "text/html; charset=utf-8";
  if (ends(".json")) return "application/json; charset=utf-8";
  if (ends(".xml")) return "application/xml; charset=utf-8";
  if (ends(".txt") || ends(".log") || ends(".ini") || ends(".cfg") ||
      ends(".conf") || ends(".sh") || ends(".md") || ends(".yml") ||
      ends(".yaml") || ends(".csv"))
    return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

void handle_fs_download(int fd, const std::string &file_path, bool inline_view = false,
                        const std::string &range_hdr = "") {
  if (!is_safe_abs_path(file_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }
  struct stat st {};
  if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    send_json(fd, 404, "{\"ok\":false,\"message\":\"File not found\"}");
    return;
  }
  const uint64_t total_sz = static_cast<uint64_t>(st.st_size);
  uint64_t r_start = 0;
  uint64_t r_end = total_sz > 0 ? (total_sz - 1) : 0;
  bool is_range = false;
  if (total_sz > 0 && range_hdr.rfind("bytes=", 0) == 0) {
    const std::string spec = range_hdr.substr(6);
    const size_t dash = spec.find('-');
    if (dash != std::string::npos) {
      const std::string s1 = spec.substr(0, dash);
      const std::string s2 = spec.substr(dash + 1);
      if (!s1.empty()) {
        r_start = std::strtoull(s1.c_str(), nullptr, 10);
        r_end = s2.empty() ? (total_sz - 1) : std::strtoull(s2.c_str(), nullptr, 10);
      } else if (!s2.empty()) {
        const uint64_t suf = std::strtoull(s2.c_str(), nullptr, 10);
        r_start = suf >= total_sz ? 0 : (total_sz - suf);
        r_end = total_sz - 1;
      }
      if (r_start <= r_end && r_end < total_sz)
        is_range = true;
    }
  }
  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0) {
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to open file\"}");
    return;
  }
  if (is_range && r_start > 0 && ::lseek(in_fd, static_cast<off_t>(r_start), SEEK_SET) < 0) {
    ::close(in_fd);
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Seek failed\"}");
    return;
  }
  const uint64_t send_len = total_sz == 0 ? 0 : (is_range ? (r_end - r_start + 1) : total_sz);
  const size_t sl = file_path.find_last_of('/');
  const std::string fname =
      sl == std::string::npos ? file_path : file_path.substr(sl + 1);
  char hdr[640];
  int hn = 0;
  if (is_range) {
    hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 206 Partial Content\r\nContent-Type: %s\r\n"
        "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
        "Content-Length: %llu\r\nCache-Control: max-age=60\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        guess_mime(file_path), static_cast<unsigned long long>(r_start),
        static_cast<unsigned long long>(r_end), static_cast<unsigned long long>(total_sz),
        static_cast<unsigned long long>(send_len));
  } else if (inline_view) {
    hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nAccept-Ranges: bytes\r\n"
        "Content-Length: %llu\r\nCache-Control: max-age=60\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        guess_mime(file_path), static_cast<unsigned long long>(send_len));
  } else {
    hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
        "Content-Length: %llu\r\nContent-Disposition: attachment; filename=\"%s\"\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        static_cast<unsigned long long>(send_len), fname.c_str());
  }
  if (hn > 0 && !write_all_fd(fd, hdr, static_cast<size_t>(hn))) {
    ::close(in_fd);
    return;
  }

  std::vector<char> buf(kIoBufBytes);
  uint64_t rem = send_len;
  while (rem > 0) {
    const size_t want = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
    const ssize_t n = ::read(in_fd, buf.data(), want);
    if (n <= 0)
      break;
    size_t off = 0;
    while (off < static_cast<size_t>(n)) {
      const ssize_t w = send(fd, buf.data() + off, static_cast<size_t>(n) - off, 0);
      if (w <= 0) {
        ::close(in_fd);
        return;
      }
      off += static_cast<size_t>(w);
    }
    rem -= static_cast<uint64_t>(n);
  }
  ::close(in_fd);
}

inline uint32_t read_be32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

inline uint16_t read_le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t read_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

bool read_at(int fd, uint64_t offset, void *buf, size_t len) {
  if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0)
    return false;
  size_t got = 0;
  auto *dst = static_cast<uint8_t *>(buf);
  while (got < len) {
    const ssize_t n = ::read(fd, dst + got, len - got);
    if (n <= 0)
      return false;
    got += static_cast<size_t>(n);
  }
  return true;
}

struct SfoFields {
  std::string title;
  std::string title_id;
  std::string category;
  std::string version;
};

void parse_sfo_bytes(const uint8_t *sfo, size_t sfo_sz, SfoFields &out) {
  if (!sfo || sfo_sz < 20u || read_le32(sfo) != 0x46535000u)
    return;
  const uint32_t key_tbl = read_le32(sfo + 8);
  const uint32_t data_tbl = read_le32(sfo + 12);
  const uint32_t cnt = read_le32(sfo + 16);
  std::string app_ver;
  std::string pkg_ver;
  for (uint32_t i = 0; i < cnt; ++i) {
    const size_t idx_off = 20u + static_cast<size_t>(i) * 16u;
    if (idx_off + 16u > sfo_sz)
      break;
    const uint16_t k_off = read_le16(sfo + idx_off);
    const uint16_t fmt = read_le16(sfo + idx_off + 2);
    const uint32_t d_len = read_le32(sfo + idx_off + 4);
    const uint32_t d_off = read_le32(sfo + idx_off + 12);
    const size_t k_abs = static_cast<size_t>(key_tbl) + k_off;
    const size_t d_abs = static_cast<size_t>(data_tbl) + d_off;
    if (k_abs >= sfo_sz || d_abs >= sfo_sz)
      continue;
    size_t k_end = k_abs;
    while (k_end < sfo_sz && sfo[k_end] != 0)
      ++k_end;
    const std::string key(reinterpret_cast<const char *>(sfo + k_abs), k_end - k_abs);
    if (fmt == 0x0204u && d_abs + d_len <= sfo_sz) {
      size_t v_len = d_len;
      while (v_len > 0 && sfo[d_abs + v_len - 1] == 0)
        --v_len;
      const std::string val(reinterpret_cast<const char *>(sfo + d_abs), v_len);
      if (key == "TITLE")
        out.title = val;
      else if (key == "TITLE_ID" && !val.empty())
        out.title_id = val;
      else if (key == "CATEGORY")
        out.category = val;
      else if (key == "APP_VER")
        app_ver = val;
      else if (key == "VERSION")
        pkg_ver = val;
    }
  }
  out.version = !app_ver.empty() ? app_ver : pkg_ver;
}

const char *pkg_entry_name(uint32_t id) {
  switch (id) {
    case 0x1000u: return "param.sfo";
    case 0x1001u: return "playgo-chunk.dat";
    case 0x1002u: return "playgo-chunk.sha";
    case 0x1003u: return "playgo-manifest.xml";
    case 0x1004u: return "pronunciation.xml";
    case 0x1005u: return "pronunciation.sig";
    case 0x1006u: return "pic1.png";
    case 0x1007u: return "pubtoolinfo.dat";
    case 0x1008u: return "app_playgo-chunk.dat";
    case 0x1200u: return "icon0.png";
    case 0x1220u: return "pic0.png";
    case 0x1240u: return "pic1.png";
    case 0x1260u: return "snd0.at9";
    case 0x1280u: return "changeinfo.xml";
    default: return nullptr;
  }
}

struct PkgEntryInfo {
  uint32_t id = 0;
  std::string name;
  uint32_t offset = 0;
  uint32_t size = 0;
};

struct PkgMeta {
  bool valid = false;
  uint64_t file_size = 0;
  std::string content_id;
  std::string title_id;
  std::string title;
  std::string category;
  std::string version;
  bool has_sfo = false;
  uint32_t sfo_off = 0;
  uint32_t sfo_size = 0;
  bool has_icon = false;
  uint32_t icon_off = 0;
  uint32_t icon_size = 0;
  std::vector<PkgEntryInfo> entries;
};

PkgMeta inspect_pkg_file(const std::string &file_path) {
  PkgMeta meta;
  struct stat st {};
  if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    return meta;
  meta.file_size = static_cast<uint64_t>(st.st_size);
  if (meta.file_size < 0x80)
    return meta;

  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0)
    return meta;

  uint8_t hdr[0x80] = {};
  if (!read_at(in_fd, 0, hdr, sizeof(hdr)) || read_be32(hdr) != 0x7F434E54u) {
    ::close(in_fd);
    return meta;
  }
  meta.valid = true;

  const char *cid_ptr = reinterpret_cast<const char *>(hdr + 0x40);
  size_t cid_len = 0;
  while (cid_len < 36 && cid_ptr[cid_len] != '\0')
    ++cid_len;
  meta.content_id.assign(cid_ptr, cid_len);

  const char *tid_ptr = reinterpret_cast<const char *>(hdr + 0x47);
  size_t tid_len = 0;
  while (tid_len < 9 && tid_ptr[tid_len] != '\0')
    ++tid_len;
  meta.title_id.assign(tid_ptr, tid_len);

  const uint32_t entry_count = read_be32(hdr + 0x10);
  const uint32_t table_off = read_be32(hdr + 0x18);
  const uint32_t max_entries = entry_count > 4096u ? 4096u : entry_count;
  if (static_cast<uint64_t>(table_off) + static_cast<uint64_t>(max_entries) * 32ULL <= meta.file_size) {
    std::vector<uint8_t> table(static_cast<size_t>(max_entries) * 32u);
    if (read_at(in_fd, table_off, table.data(), table.size())) {
      for (uint32_t i = 0; i < max_entries; ++i) {
        const uint8_t *e = table.data() + static_cast<size_t>(i) * 32u;
        const uint32_t id = read_be32(e);
        const uint32_t off = read_be32(e + 16);
        const uint32_t sz = read_be32(e + 20);
        if (id == 0x1000u && sz > 0 && static_cast<uint64_t>(off) + sz <= meta.file_size) {
          meta.has_sfo = true;
          meta.sfo_off = off;
          meta.sfo_size = sz;
        } else if (id == 0x1200u && sz > 0 && static_cast<uint64_t>(off) + sz <= meta.file_size) {
          meta.has_icon = true;
          meta.icon_off = off;
          meta.icon_size = sz;
        }
        const char *ename = pkg_entry_name(id);
        if (ename && sz > 0 && static_cast<uint64_t>(off) + sz <= meta.file_size &&
            meta.entries.size() < 32u) {
          meta.entries.push_back({id, ename, off, sz});
        }
      }
    }
  }

  if (meta.has_sfo && meta.sfo_size >= 20u && meta.sfo_size <= 262144u) {
    std::vector<uint8_t> sfo(meta.sfo_size);
    if (read_at(in_fd, meta.sfo_off, sfo.data(), sfo.size())) {
      SfoFields sf{};
      parse_sfo_bytes(sfo.data(), sfo.size(), sf);
      meta.title = sf.title;
      if (!sf.title_id.empty()) meta.title_id = sf.title_id;
      meta.category = sf.category;
      meta.version = sf.version;
    }
  }

  ::close(in_fd);
  return meta;
}

void stream_pkg_range(int fd, const std::string &file_path, uint32_t offset,
                      uint32_t size, const char *ctype,
                      const std::string &attach_name) {
  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0) {
    send_response(fd, 500, "Internal Server Error", "text/plain", "Open failed", 11);
    return;
  }
  if (::lseek(in_fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
    ::close(in_fd);
    send_response(fd, 500, "Internal Server Error", "text/plain", "Seek failed", 11);
    return;
  }
  char hdr[512];
  const int hn = attach_name.empty()
      ? std::snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
            "Content-Length: %u\r\nCache-Control: public, max-age=300\r\n"
            "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
            ctype, size)
      : std::snprintf(
            hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
            "Content-Length: %u\r\nContent-Disposition: attachment; filename=\"%s\"\r\n"
            "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
            ctype, size, attach_name.c_str());
  if (hn <= 0 || !write_all_fd(fd, hdr, static_cast<size_t>(hn))) {
    ::close(in_fd);
    return;
  }
  std::vector<uint8_t> buf(65536);
  uint32_t rem = size;
  while (rem > 0) {
    const size_t to_read = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
    const ssize_t n = ::read(in_fd, buf.data(), to_read);
    if (n <= 0)
      break;
    size_t off = 0;
    while (off < static_cast<size_t>(n)) {
      const ssize_t w = send(fd, buf.data() + off, static_cast<size_t>(n) - off, 0);
      if (w <= 0) {
        ::close(in_fd);
        return;
      }
      off += static_cast<size_t>(w);
    }
    rem -= static_cast<uint32_t>(n);
  }
  ::close(in_fd);
}

void handle_pkg_preview(int fd, const std::string &file_path) {
  if (!is_safe_abs_path(file_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }
  const PkgMeta m = inspect_pkg_file(file_path);
  if (!m.valid) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Not a valid PS4 PKG\"}");
    return;
  }
  std::string json = "{\"ok\":true";
  json += ",\"title\":\"" + json_escape(m.title) + "\"";
  json += ",\"title_id\":\"" + json_escape(m.title_id) + "\"";
  json += ",\"content_id\":\"" + json_escape(m.content_id) + "\"";
  json += ",\"category\":\"" + json_escape(m.category) + "\"";
  json += ",\"version\":\"" + json_escape(m.version) + "\"";
  json += ",\"size\":" + std::to_string(m.file_size);
  json += ",\"has_icon\":" + std::string(m.has_icon ? "true" : "false");
  json += ",\"entries\":[";
  for (size_t i = 0; i < m.entries.size(); ++i) {
    if (i > 0) json += ",";
    json += "{\"id\":" + std::to_string(m.entries[i].id) +
            ",\"name\":\"" + json_escape(m.entries[i].name) +
            "\",\"size\":" + std::to_string(m.entries[i].size) + "}";
  }
  json += "]}";
  send_json(fd, 200, json);
}

void handle_pkg_icon(int fd, const std::string &file_path) {
  if (!is_safe_abs_path(file_path)) {
    send_response(fd, 400, "Bad Request", "text/plain", "Invalid path", 12);
    return;
  }
  const PkgMeta m = inspect_pkg_file(file_path);
  if (!m.valid || !m.has_icon || m.icon_size > 16u * 1024u * 1024u) {
    send_response(fd, 404, "Not Found", "text/plain", "No icon", 7);
    return;
  }
  stream_pkg_range(fd, file_path, m.icon_off, m.icon_size, "image/png", "");
}

void handle_pkg_entry(int fd, const std::string &file_path, const std::string &id_str) {
  if (!is_safe_abs_path(file_path) || id_str.empty()) {
    send_response(fd, 400, "Bad Request", "text/plain", "Invalid request", 15);
    return;
  }
  const uint32_t req_id = static_cast<uint32_t>(std::strtoul(id_str.c_str(), nullptr, 0));
  const PkgMeta m = inspect_pkg_file(file_path);
  if (!m.valid) {
    send_response(fd, 404, "Not Found", "text/plain", "Invalid PKG", 11);
    return;
  }
  for (const auto &e : m.entries) {
    if (e.id == req_id && e.size <= 32u * 1024u * 1024u) {
      stream_pkg_range(fd, file_path, e.offset, e.size, guess_mime(e.name), e.name);
      return;
    }
  }
  send_response(fd, 404, "Not Found", "text/plain", "Entry not found", 15);
}

void handle_fs_read(int fd, const std::string &file_path) {
  if (!is_safe_abs_path(file_path)) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
    return;
  }
  struct stat st {};
  if (::stat(file_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    send_json(fd, 404, "{\"ok\":false,\"message\":\"File not found\"}");
    return;
  }
  if (static_cast<size_t>(st.st_size) > kMaxTextEditBytes) {
    send_json(fd, 400, "{\"ok\":false,\"message\":\"File too large for text editor (max 512 KB)\"}");
    return;
  }
  const int in_fd = ::open(file_path.c_str(), O_RDONLY);
  if (in_fd < 0) {
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot open file\"}");
    return;
  }
  std::string content(static_cast<size_t>(st.st_size), '\0');
  size_t off = 0;
  while (off < content.size()) {
    const ssize_t n = ::read(in_fd, content.data() + off, content.size() - off);
    if (n <= 0)
      break;
    off += static_cast<size_t>(n);
  }
  content.resize(off);
  ::close(in_fd);
  send_json(fd, 200, "{\"ok\":true,\"content\":\"" + json_escape(content) + "\"}");
}

bool stream_upload_to_file(int fd, const std::string &req, size_t body_off,
                           uint64_t content_len, const std::string &dest) {
  const int out_fd = ::open(dest.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0)
    return false;
  uint64_t written = 0;
  bool ok = true;
  if (req.size() > body_off) {
    const size_t avail = req.size() - body_off;
    const size_t take = content_len > 0 ? std::min<uint64_t>(avail, content_len) : avail;
    ok = write_all_fd(out_fd, req.data() + body_off, take);
    written += take;
  }
  std::vector<char> io_buf(kIoBufBytes);
  while (ok && (content_len == 0 || written < content_len)) {
    const size_t want = content_len > 0
                            ? static_cast<size_t>(std::min<uint64_t>(io_buf.size(), content_len - written))
                            : io_buf.size();
    const ssize_t n = recv(fd, io_buf.data(), want, 0);
    if (n == 0)
      break;
    if (n < 0) {
      if (errno == EINTR)
        continue;
      ok = false;
      break;
    }
    ok = write_all_fd(out_fd, io_buf.data(), static_cast<size_t>(n));
    written += static_cast<size_t>(n);
  }
  ::close(out_fd);
  if (!ok || (content_len > 0 && written < content_len)) {
    (void)::unlink(dest.c_str());
    return false;
  }
  return true;
}

bool proxy_http_host(const std::string &host_ip, uint16_t port,
                     const std::string &method,
                     const std::string &path_and_query,
                     const std::string &req_body, int &out_status,
                     std::string &out_body) {
  out_status = 502;
  out_body.clear();
  const int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0)
    return false;
  struct timeval tv {3, 0};
  (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_in sin {};
  sin.sin_family = AF_INET;
  sin.sin_port = htons(port);
  if (::inet_pton(AF_INET, host_ip.c_str(), &sin.sin_addr) != 1) {
    ::close(s);
    return false;
  }
  if (::connect(s, reinterpret_cast<struct sockaddr *>(&sin), sizeof(sin)) != 0) {
    ::close(s);
    return false;
  }
  std::string req = method + " " + path_and_query + " HTTP/1.0\r\n"
                    "Host: " + host_ip + "\r\nConnection: close\r\n";
  if (!req_body.empty()) {
    req += "Content-Type: application/json\r\nContent-Length: " +
           std::to_string(req_body.size()) + "\r\n";
  }
  req += "\r\n" + req_body;
  size_t off = 0;
  while (off < req.size()) {
    const ssize_t w = ::send(s, req.data() + off, req.size() - off, 0);
    if (w <= 0) {
      ::close(s);
      return false;
    }
    off += static_cast<size_t>(w);
  }
  std::string raw;
  char buf[4096];
  while (raw.size() < 2u * 1024u * 1024u) {
    const ssize_t n = ::recv(s, buf, sizeof(buf), 0);
    if (n <= 0)
      break;
    raw.append(buf, static_cast<size_t>(n));
  }
  ::close(s);
  const size_t sep = raw.find("\r\n\r\n");
  if (sep == std::string::npos)
    return false;
  out_status = 200;
  const size_t sp = raw.find(' ');
  if (sp != std::string::npos && sp + 1 < sep) {
    out_status = std::atoi(raw.c_str() + sp + 1);
    if (out_status <= 0)
      out_status = 200;
  }
  out_body = raw.substr(sep + 4);
  return true;
}

bool proxy_local_http(uint16_t port, const std::string &method,
                      const std::string &path_and_query,
                      const std::string &req_body, int &out_status,
                      std::string &out_body) {
  return proxy_http_host("127.0.0.1", port, method, path_and_query, req_body,
                         out_status, out_body);
}

struct DlQueueItem {
  uint64_t id = 0;
  std::string url;
  std::string name;
  std::string dest;
  std::string status = "queued"; // queued, downloading, installing, done, error, cancelled
  std::string error;
  bool auto_install = true;
  bool delete_after = false;
  bool cancelled = false;
};

std::mutex g_dlq_mu;
std::vector<DlQueueItem> g_dlq;
uint64_t g_dlq_next_id = 1;
bool g_dlq_worker_running = false;

void *dlq_worker(void *) {
  for (;;) {
    DlQueueItem cur{};
    {
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      bool found = false;
      for (auto &it : g_dlq) {
        if (it.status == "queued" && !it.cancelled) {
          it.status = "downloading";
          cur = it;
          found = true;
          break;
        }
      }
      if (!found) {
        g_dlq_worker_running = false;
        maybe_trigger_post_task_power();
        return nullptr;
      }
    }
    (void)::mkdir(kPkgStageDir, 0777);
    std::string err;
    const bool ok = download_http_pkg(cur.url, cur.dest, err, false);
    bool was_cancelled = false;
    {
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      for (auto &it : g_dlq) {
        if (it.id == cur.id) {
          was_cancelled = it.cancelled;
          break;
        }
      }
    }
    if (was_cancelled) {
      (void)::unlink(cur.dest.c_str());
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      for (auto &it : g_dlq) {
        if (it.id == cur.id) { it.status = "cancelled"; break; }
      }
      continue;
    }
    if (!ok) {
      (void)::unlink(cur.dest.c_str());
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      for (auto &it : g_dlq) {
        if (it.id == cur.id) {
          it.status = "error";
          it.error = err.empty() ? "Download failed" : err;
          break;
        }
      }
      continue;
    }
    bool installed_ok = true;
    if (cur.auto_install && cur.dest.size() >= 4 &&
        strcasecmp(cur.dest.c_str() + cur.dest.size() - 4, ".pkg") == 0) {
      {
        std::lock_guard<std::mutex> lock(g_dlq_mu);
        for (auto &it : g_dlq) {
          if (it.id == cur.id) { it.status = "installing"; break; }
        }
      }
      installed_ok = max::daemon::install_pkg({cur.dest, {}, 0, false}).status ==
                     max::daemon::PkgInstallStatus::Started;
      if (installed_ok && cur.delete_after)
        (void)::unlink(cur.dest.c_str());
    }
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    for (auto &it : g_dlq) {
      if (it.id == cur.id) {
        it.status = installed_ok ? "done" : "error";
        if (!installed_ok) it.error = "ShellUI install failed";
        break;
      }
    }
  }
}

void ensure_dlq_worker_locked() {
  if (g_dlq_worker_running)
    return;
  g_dlq_worker_running = true;
  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, dlq_worker, nullptr) != 0)
    g_dlq_worker_running = false;
  pthread_attr_destroy(&attr);
}

void handle_system_diag_zip(int fd) {
  static std::atomic<uint64_t> g_diag_seq{0};
  (void)::mkdir("/data/MaxHEN/tmp", 0777);
  const std::string zip_path = "/data/MaxHEN/tmp/maxhen_diag_" +
                               std::to_string(g_diag_seq.fetch_add(1, std::memory_order_relaxed)) + ".zip";
  (void)::unlink(zip_path.c_str());

  mz_zip_archive za{};
  if (!mz_zip_writer_init_file(&za, zip_path.c_str(), 0)) {
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot init diag zip\"}");
    return;
  }

  int cpu_t = 0, soc_t = 0;
  (void)sceKernelGetCpuTemperature(&cpu_t);
  (void)sceKernelGetSocSensorTemperature(0, &soc_t);
  struct statvfs sv_data {}, sv_user {}, sv_usb {};
  const uint64_t df = (::statvfs("/data", &sv_data) == 0) ? static_cast<uint64_t>(sv_data.f_bavail) * sv_data.f_frsize : 0;
  const uint64_t uf = (::statvfs("/user", &sv_user) == 0) ? static_cast<uint64_t>(sv_user.f_bavail) * sv_user.f_frsize : 0;
  const uint64_t usbf = (::statvfs("/mnt/usb0", &sv_usb) == 0) ? static_cast<uint64_t>(sv_usb.f_bavail) * sv_usb.f_frsize : 0;
  std::string gtid;
  int gappid = 0;
  const bool has_game = get_running_app_tid(gtid, gappid);
  std::string summary = std::string("MaxHEN Diagnostics\nVersion: ") + MAXHEN_VERSION +
                        "\nCPU Temp: " + std::to_string(cpu_t) + " C\n" +
                        "SoC Temp: " + std::to_string(soc_t) + " C\n" +
                        "Game TID: " + (has_game ? gtid : "none") + "\n" +
                        "Game PID: " + std::to_string(has_game ? get_game_pid() : -1) + "\n" +
                        "ps4mount(:8770): " + (is_port_open_local(8770) ? "online" : "offline") + "\n" +
                        "/data free: " + std::to_string(df) + "\n" +
                        "/user free: " + std::to_string(uf) + "\n" +
                        "/mnt/usb0 free: " + std::to_string(usbf) + "\n";
  (void)mz_zip_writer_add_mem(&za, "summary.txt", summary.data(), summary.size(), MZ_DEFAULT_COMPRESSION);

  const char *single_files[] = {"/data/MaxHEN/config.ini", "/data/MaxHEN/daemon.log", "/data/MaxHEN/shellui.log"};
  for (const char *fp : single_files) {
    struct stat st {};
    if (::stat(fp, &st) == 0 && S_ISREG(st.st_mode)) {
      const char *base = std::strrchr(fp, '/');
      (void)mz_zip_writer_add_file(&za, base ? base + 1 : fp, fp, nullptr, 0, MZ_DEFAULT_COMPRESSION);
    }
  }
  const bool ok = mz_zip_writer_finalize_archive(&za);
  mz_zip_writer_end(&za);
  if (!ok) {
    (void)::unlink(zip_path.c_str());
    send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to finalize diag zip\"}");
    return;
  }
  handle_fs_download(fd, zip_path, false);
  (void)::unlink(zip_path.c_str());
}

std::mutex g_np_mu;
std::string g_np_title;
std::string g_np_artist;
std::string g_np_album;
std::string g_np_cover;

void write_now_playing_locked() {
  if (FILE *fp = std::fopen("/data/MaxHEN/now_playing.txt.tmp", "w")) {
    std::fprintf(fp, "%s\n%s\n%s\n%s\n", g_np_title.c_str(),
                 g_np_artist.c_str(), g_np_album.c_str(), g_np_cover.c_str());
    std::fclose(fp);
    (void)::chmod("/data/MaxHEN/now_playing.txt.tmp", 0666);
    (void)::rename("/data/MaxHEN/now_playing.txt.tmp",
                   "/data/MaxHEN/now_playing.txt");
  }
}

void now_playing_set_meta(const std::string &title, const std::string &artist,
                          const std::string &album) {
  std::lock_guard<std::mutex> lk(g_np_mu);
  g_np_title = title;
  g_np_artist = artist;
  g_np_album = album;
  write_now_playing_locked();
}

void now_playing_set_cover(const std::vector<uint8_t> &img) {
  std::lock_guard<std::mutex> lk(g_np_mu);
  static uint32_t g_cover_seq = 0;
  (void)::unlink("/data/MaxHEN/now_playing_cover.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover.jpg");
  (void)::unlink("/data/MaxHEN/now_playing_cover_0.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover_0.jpg");
  (void)::unlink("/data/MaxHEN/now_playing_cover_1.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover_1.jpg");
  g_np_cover.clear();
  if (img.size() >= 8) {
    const bool is_png = (img[0] == 0x89 && img[1] == 0x50 && img[2] == 0x4E &&
                         img[3] == 0x47);
    const unsigned slot = (g_cover_seq++) & 1u;
    char dest[128]{};
    std::snprintf(dest, sizeof(dest), "/data/MaxHEN/now_playing_cover_%u.%s",
                  slot, is_png ? "png" : "jpg");
    const int cfd = ::open(dest, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (cfd >= 0) {
      size_t off = 0;
      while (off < img.size()) {
        const ssize_t w = ::write(cfd, img.data() + off, img.size() - off);
        if (w <= 0)
          break;
        off += static_cast<size_t>(w);
      }
      ::close(cfd);
      if (off == img.size()) {
        (void)::chmod(dest, 0666);
        g_np_cover = std::string("/user") + dest;
      }
    }
  }
  if (!g_np_title.empty() || !g_np_cover.empty())
    write_now_playing_locked();
}

void now_playing_clear() {
  std::lock_guard<std::mutex> lk(g_np_mu);
  g_np_title.clear();
  g_np_artist.clear();
  g_np_album.clear();
  g_np_cover.clear();
  (void)::unlink("/data/MaxHEN/now_playing.txt");
  (void)::unlink("/data/MaxHEN/now_playing_cover.png");
  (void)::unlink("/data/MaxHEN/now_playing_cover.jpg");
}

void handle_client(int fd) {
  std::string req;
  req.reserve(2048);
  char tmp[4096];
  size_t hdr_end = std::string::npos;
  while (req.size() < kMaxHeaderBytes) {
    const ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
    if (n <= 0)
      return;
    req.append(tmp, static_cast<size_t>(n));
    hdr_end = req.find("\r\n\r\n");
    if (hdr_end != std::string::npos)
      break;
  }
  if (hdr_end == std::string::npos)
    return;

  const std::string_view hdr_view(req.data(), hdr_end);
  const size_t line_end = hdr_view.find("\r\n");
  if (line_end == std::string_view::npos)
    return;
  const std::string_view req_line = hdr_view.substr(0, line_end);
  const size_t sp1 = req_line.find(' ');
  const size_t sp2 = sp1 == std::string_view::npos ? sp1 : req_line.find(' ', sp1 + 1);
  if (sp1 == std::string_view::npos || sp2 == std::string_view::npos)
    return;
  const std::string_view method = req_line.substr(0, sp1);
  const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
  const size_t qm = target.find('?');
  const std::string_view path =
      qm == std::string_view::npos ? target : target.substr(0, qm);
  const std::string_view query =
      qm == std::string_view::npos ? std::string_view() : target.substr(qm + 1);

  uint64_t content_len = 0;
  size_t cl_pos = hdr_view.find("Content-Length:");
  if (cl_pos == std::string_view::npos)
    cl_pos = hdr_view.find("content-length:");
  if (cl_pos != std::string_view::npos) {
    content_len = std::strtoull(hdr_view.data() + cl_pos + 15, nullptr, 10);
  }
  const size_t body_off = hdr_end + 4;

  if (method == "GET" && path == "/manifest.json") {
    send_json(fd, 200,
              "{\"name\":\"MaxHEN Studio\",\"short_name\":\"MaxHEN\","
              "\"start_url\":\"/\",\"display\":\"standalone\","
              "\"background_color\":\"#070b14\",\"theme_color\":\"#38bdf8\","
              "\"icons\":[{\"src\":\"/icon.png\",\"sizes\":\"192x192\",\"type\":\"image/png\"}]}");
    return;
  }
  if (method == "GET" && path == "/api/qr.png") {
    struct stat qst {};
    if (::stat("/data/MaxHEN/webui_qr.png", &qst) != 0) {
      char ip[64] = {};
      if (max_net_get_ip_address(ip, sizeof(ip)) == 0 && ip[0]) {
        (void)::mkdir("/data/MaxHEN", 0777);
        (void)max::daemon::webui_qr::generate_qr_png(
            std::string("http://") + ip + ":9080/", "/data/MaxHEN/webui_qr.png");
      }
    }
    handle_fs_download(fd, "/data/MaxHEN/webui_qr.png", true, "");
    return;
  }
  if (method == "GET" && path == "/api/screen/latest") {
    std::string newest_path;
    time_t newest_mtime = 0;
    auto scan_latest = [&](auto &self, const std::string &dir, int depth) -> void {
      if (depth > 3)
        return;
      DIR *d = ::opendir(dir.c_str());
      if (!d)
        return;
      while (const dirent *de = ::readdir(d)) {
        if (de->d_name[0] == '.')
          continue;
        const std::string p = dir + "/" + de->d_name;
        struct stat fst {};
        if (::stat(p.c_str(), &fst) != 0)
          continue;
        if (S_ISDIR(fst.st_mode)) {
          self(self, p, depth + 1);
        } else if (S_ISREG(fst.st_mode)) {
          const std::string nm(de->d_name);
          const bool is_img =
              (nm.size() > 4 &&
               (nm.rfind(".jpg") == nm.size() - 4 ||
                nm.rfind(".png") == nm.size() - 4 ||
                nm.rfind(".JPG") == nm.size() - 4 ||
                nm.rfind(".PNG") == nm.size() - 4));
          if (is_img && fst.st_mtime >= newest_mtime) {
            newest_mtime = fst.st_mtime;
            newest_path = p;
          }
        }
      }
      ::closedir(d);
    };
    scan_latest(scan_latest, "/user/av_contents/photo", 0);
    if (newest_path.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No capture found\"}");
      return;
    }
    handle_fs_download(fd, newest_path, true, "");
    return;
  }
  if (method == "GET" && path == "/icon.png") {
    handle_fs_download(fd, "/data/MaxHEN/maxhen.png", true, "");
    return;
  }
  if (method == "GET" && path == "/api/playtime") {
    send_json(fd, 200, max::daemon::game_profiles::get_playtime_json());
    return;
  }
  if (method == "GET" && path == "/api/profiles") {
    const std::string tid = query_param(query, "tid");
    send_json(fd, 200, max::daemon::game_profiles::get_profile_json(tid));
    return;
  }
  if (method == "GET" && path == "/api/hero-theme") {
    std::string accent = "cyan";
    if (FILE *fp = std::fopen("/data/MaxHEN/hero_theme.cfg", "r")) {
      char buf[128];
      while (std::fgets(buf, sizeof(buf), fp)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
          line.pop_back();
        if (line.rfind("accent=", 0) == 0)
          accent = line.substr(7);
      }
      std::fclose(fp);
    }
    send_json(fd, 200, "{\"ok\":true,\"accent\":\"" + json_escape(accent) + "\"}");
    return;
  }
  if (method == "GET" && path == "/") {
    const size_t html_len =
        static_cast<size_t>(max_web_studio_html_end - max_web_studio_html_start);
    const std::string hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(html_len) + "\r\n\r\n";
    auto send_buf = [fd](const char *data, size_t len) -> bool {
      size_t sent = 0;
      while (sent < len) {
        const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0)
          return false;
        sent += static_cast<size_t>(n);
      }
      return true;
    };
    if (send_buf(hdr.data(), hdr.size()) && html_len > 0) {
      size_t off = 0;
      while (off < html_len) {
        const size_t chunk = (html_len - off) > 32768 ? 32768 : (html_len - off);
        if (!send_buf(max_web_studio_html_start + off, chunk))
          break;
        off += chunk;
      }
    }
    return;
  }
  if (method == "GET" && path == "/api/info") {
    handle_info(fd);
    return;
  }
  if (method == "GET" && path == "/api/audio/status") {
    const auto st = max::daemon::remote_audio::status();
    std::string j = "{\"ok\":true,\"ready\":";
    j += st.ready ? "true" : "false";
    j += ",\"playing\":";
    j += st.playing ? "true" : "false";
    j += ",\"paused\":";
    j += st.paused ? "true" : "false";
    j += ",\"gen\":" + std::to_string(st.gen);
    j += ",\"buffered_ms\":" + std::to_string(st.buffered_ms);
    j += ",\"played_ms\":" + std::to_string(st.played_ms);
    j += ",\"volume\":" + std::to_string(st.volume);
    j += ",\"title\":\"" + json_escape(st.title) + "\"";
    j += ",\"error\":\"" + json_escape(st.error) + "\"";
    j += ",\"port\":\"" + json_escape(st.port_info) + "\"}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "GET" && path == "/api/fs/stat_size") {
    std::string dir = query_param(query, "dir");
    const std::string rel = query_param(query, "rel");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    if (!is_safe_abs_path(dir) || rel.empty() ||
        rel.find("..") != std::string::npos || rel.front() == '/') {
      send_json(fd, 400, "{\"ok\":false,\"size\":0}");
      return;
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + rel;
    struct stat st {};
    const uint64_t sz =
        (::stat(dest.c_str(), &st) == 0 && S_ISREG(st.st_mode))
            ? static_cast<uint64_t>(st.st_size)
            : 0;
    send_json(fd, 200, "{\"ok\":true,\"size\":" + std::to_string(sz) + "}");
    return;
  }
  if (method == "GET" && path == "/api/fs/list") {
    handle_fs_list(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/fs/download") {
    std::string range_hdr;
    size_t rp = hdr_view.find("\r\nRange:");
    if (rp == std::string_view::npos) rp = hdr_view.find("\r\nrange:");
    if (rp != std::string_view::npos) {
      size_t vs = rp + 8;
      while (vs < hdr_view.size() && hdr_view[vs] == ' ') ++vs;
      const size_t ve = hdr_view.find("\r\n", vs);
      if (ve != std::string_view::npos)
        range_hdr.assign(hdr_view.data() + vs, ve - vs);
    }
    handle_fs_download(fd, query_param(query, "path"), query_param(query, "inline") == "1", range_hdr);
    return;
  }
  if (method == "GET" && path == "/api/pkg/preview") {
    handle_pkg_preview(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/pkg/icon") {
    handle_pkg_icon(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/pkg/entry") {
    handle_pkg_entry(fd, query_param(query, "path"), query_param(query, "id"));
    return;
  }
  if (method == "GET" && path == "/api/games/list") {
    std::vector<std::string> tids;
    DIR *d = ::opendir("/user/appmeta");
    if (d) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        const std::string n = de->d_name;
        if (n.size() == 9 && (n.rfind("CUSA", 0) == 0 || n.rfind("PPSA", 0) == 0))
          tids.push_back(n);
      }
      ::closedir(d);
    }
    std::sort(tids.begin(), tids.end());
    std::string rtid;
    int rappid = 0;
    (void)get_running_app_tid(rtid, rappid);
    std::string json = "{\"ok\":true,\"runningTid\":\"" + json_escape(rtid) + "\",\"games\":[";
    for (size_t i = 0; i < tids.size(); ++i) {
      if (i > 0)
        json += ",";
      const std::string &tid = tids[i];
      const std::string icon = "/user/appmeta/" + tid + "/icon0.png";
      const bool has_icon = path_exists(icon);
      std::string g_title, g_ver;
      const std::string sfo_path = "/user/appmeta/" + tid + "/param.sfo";
      const std::string jsn_path = "/user/appmeta/" + tid + "/param.json";
      struct stat st {};
      if (::stat(sfo_path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
          st.st_size >= 20 && st.st_size <= 262144) {
        const int sfd = ::open(sfo_path.c_str(), O_RDONLY);
        if (sfd >= 0) {
          std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
          if (read_at(sfd, 0, buf.data(), buf.size())) {
            SfoFields sf{};
            parse_sfo_bytes(buf.data(), buf.size(), sf);
            g_title = sf.title;
            g_ver = sf.version;
          }
          ::close(sfd);
        }
      } else if (::stat(jsn_path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
                 st.st_size > 0 && st.st_size <= 262144) {
        const int jfd = ::open(jsn_path.c_str(), O_RDONLY);
        if (jfd >= 0) {
          std::string raw(static_cast<size_t>(st.st_size), '\0');
          if (read_at(jfd, 0, raw.data(), raw.size())) {
            cJSON *root = cJSON_Parse(raw.c_str());
            if (root) {
              const cJSON *loc = cJSON_GetObjectItemCaseSensitive(root, "localizedParameters");
              if (loc && cJSON_IsObject(loc)) {
                const cJSON *en = nullptr;
                const cJSON *def_lang = cJSON_GetObjectItemCaseSensitive(loc, "defaultLanguage");
                if (def_lang && cJSON_IsString(def_lang) && def_lang->valuestring &&
                    def_lang->valuestring[0]) {
                  en = cJSON_GetObjectItemCaseSensitive(loc, def_lang->valuestring);
                }
                if (!en)
                  en = cJSON_GetObjectItemCaseSensitive(loc, "en-US");
                if (!en) {
                  for (cJSON *ch = loc->child; ch; ch = ch->next) {
                    if (cJSON_IsObject(ch) && cJSON_GetObjectItemCaseSensitive(ch, "titleName")) {
                      en = ch;
                      break;
                    }
                  }
                }
                if (en) {
                  const cJSON *tn = cJSON_GetObjectItemCaseSensitive(en, "titleName");
                  if (tn && cJSON_IsString(tn) && tn->valuestring)
                    g_title = tn->valuestring;
                }
              }
              const cJSON *cv = cJSON_GetObjectItemCaseSensitive(root, "contentVersion");
              if (cv && cJSON_IsString(cv) && cv->valuestring)
                g_ver = cv->valuestring;
              cJSON_Delete(root);
            }
          }
          ::close(jfd);
        }
      }
      json += "{\"tid\":\"" + tid + "\",\"title\":\"" + json_escape(g_title) +
              "\",\"ver\":\"" + json_escape(g_ver) + "\",\"isPs4\":" +
              (tid.rfind("CUSA", 0) == 0 ? "true" : "false") +
              ",\"hasIcon\":" + (has_icon ? "true" : "false") + "}";
    }
    json += "],\"sprx\":[";
    const auto sprxs = max::daemon::sprx_plugins::inventory();
    for (size_t i = 0; i < sprxs.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(sprxs[i].id) +
              "\",\"path\":\"" + json_escape(sprxs[i].path) +
              "\",\"enabled\":" + (sprxs[i].enabled ? "true" : "false") +
              ",\"auto_start\":" + (sprxs[i].auto_start ? "true" : "false") +
              ",\"loaded\":" + (sprxs[i].loaded_for_current_target ? "true" : "false") +
              ",\"target\":\"" + json_escape(sprxs[i].target_summary) + "\"}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/config/raw") {
    handle_fs_read(fd, "/data/MaxHEN/config.ini");
    return;
  }
  if (method == "GET" && path == "/api/fs/read") {
    handle_fs_read(fd, query_param(query, "path"));
    return;
  }
  if (method == "GET" && path == "/api/fs/info") {
    const std::string fpath = query_param(query, "path");
    const bool want_sha = query_param(query, "sha256") == "1";
    if (!is_safe_abs_path(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    struct stat st {};
    if (::lstat(fpath.c_str(), &st) != 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Not found\"}");
      return;
    }
    const bool is_dir = S_ISDIR(st.st_mode);
    uint64_t sz = is_dir ? 0 : static_cast<uint64_t>(st.st_size);
    uint64_t files = is_dir ? 0 : 1;
    if (is_dir)
      scan_size_recursive(fpath, sz, files);
    std::string sha;
    if (want_sha && !is_dir)
      (void)sha256_file_hex(fpath, sha);
    char mode_buf[16];
    std::snprintf(mode_buf, sizeof(mode_buf), "%04o",
                  static_cast<unsigned>(st.st_mode & 07777));
    std::string json = "{\"ok\":true,\"path\":\"" + json_escape(fpath) +
                       "\",\"dir\":" + (is_dir ? "true" : "false") +
                       ",\"size\":" + std::to_string(sz) +
                       ",\"files\":" + std::to_string(files) +
                       ",\"mtime\":" + std::to_string(static_cast<long long>(st.st_mtime)) +
                       ",\"mode\":\"" + mode_buf +
                       "\",\"sha256\":\"" + sha + "\"}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/logs/list") {
    std::vector<std::string> logs;
    const char *dirs[] = {"/data/MaxHEN/logs", "/data/MaxHEN"};
    for (const char *ld : dirs) {
      DIR *d = ::opendir(ld);
      if (!d)
        continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        const std::string n = de->d_name;
        if (n.size() > 4 && n.rfind(".log") == n.size() - 4)
          logs.push_back(std::string(ld) + "/" + n);
      }
      ::closedir(d);
    }
    std::sort(logs.begin(), logs.end());
    std::string json = "{\"ok\":true,\"logs\":[";
    for (size_t i = 0; i < logs.size(); ++i) {
      if (i > 0)
        json += ",";
      struct stat st {};
      const uint64_t sz =
          (::stat(logs[i].c_str(), &st) == 0) ? static_cast<uint64_t>(st.st_size) : 0;
      json += "{\"path\":\"" + json_escape(logs[i]) + "\",\"size\":" + std::to_string(sz) + "}";
    }
    json += "],\"sprx\":[";
    const auto sprxs = max::daemon::sprx_plugins::inventory();
    for (size_t i = 0; i < sprxs.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(sprxs[i].id) +
              "\",\"path\":\"" + json_escape(sprxs[i].path) +
              "\",\"enabled\":" + (sprxs[i].enabled ? "true" : "false") +
              ",\"auto_start\":" + (sprxs[i].auto_start ? "true" : "false") +
              ",\"loaded\":" + (sprxs[i].loaded_for_current_target ? "true" : "false") +
              ",\"target\":\"" + json_escape(sprxs[i].target_summary) + "\"}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/logs/tail") {
    const std::string lpath = query_param(query, "path");
    if (!is_safe_abs_path(lpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const int lfd = ::open(lpath.c_str(), O_RDONLY);
    if (lfd < 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Cannot open log\"}");
      return;
    }
    struct stat st {};
    uint64_t sz = (::fstat(lfd, &st) == 0) ? static_cast<uint64_t>(st.st_size) : 0;
    const uint64_t want = 65536;
    if (sz > want)
      (void)::lseek(lfd, static_cast<off_t>(sz - want), SEEK_SET);
    std::string content;
    char lbuf[8192];
    for (;;) {
      const ssize_t n = ::read(lfd, lbuf, sizeof(lbuf));
      if (n <= 0)
        break;
      content.append(lbuf, static_cast<size_t>(n));
      if (content.size() >= want)
        break;
    }
    ::close(lfd);
    send_json(fd, 200,
              "{\"ok\":true,\"size\":" + std::to_string(sz) +
                  ",\"content\":\"" + json_escape(content) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/cheats/list") {
    std::string files_json = "[";
    bool ffirst = true;
    DIR *cd = ::opendir("/data/MaxHEN/cheats");
    if (cd) {
      struct dirent *cde = nullptr;
      while ((cde = ::readdir(cd)) != nullptr) {
        if (cde->d_name[0] == '.') continue;
        const std::string fp = std::string("/data/MaxHEN/cheats/") + cde->d_name;
        struct stat st {};
        if (::stat(fp.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!ffirst) files_json += ",";
        ffirst = false;
        files_json += "{\"name\":\"" + json_escape(cde->d_name) +
                      "\",\"path\":\"" + json_escape(fp) +
                      "\",\"size\":" + std::to_string(static_cast<uint64_t>(st.st_size)) + "}";
      }
      ::closedir(cd);
    }
    files_json += "]";
    std::string tid;
    int app_id = 0;
    if (!get_running_app_tid(tid, app_id)) {
      send_json(fd, 200, "{\"ok\":true,\"running\":false,\"files\":" + files_json + "}");
      return;
    }
    const int pid = get_game_pid();
    std::string cheats_json = "{}", patches_json = "{}";
    auto &ipc = IPC_Client::get_instance(true);
    (void)ipc.get_game_cheats(tid, cheats_json, "runtime", pid, app_id);
    (void)ipc.get_game_patches(tid, patches_json, "runtime", pid, app_id);
    if (cheats_json.empty())
      cheats_json = "{}";
    if (patches_json.empty())
      patches_json = "{}";
    send_json(fd, 200,
              "{\"ok\":true,\"running\":true,\"tid\":\"" + json_escape(tid) +
                  "\",\"pid\":" + std::to_string(pid) + ",\"appid\":" +
                  std::to_string(app_id) + ",\"cheats\":" + cheats_json +
                  ",\"patches\":" + patches_json + ",\"files\":" + files_json + "}");
    return;
  }
  if (method == "GET" && path == "/api/tools/status") {
    const auto plugins = max::daemon::plugins::inventory();
    std::vector<std::string> payloads;
    const char *pdirs[] = {"/data/MaxHEN/payloads", "/data/payloads"};
    auto scan_payload_dir = [&](const std::string &dir_path) {
      DIR *d = ::opendir(dir_path.c_str());
      if (!d)
        return;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        const std::string n = de->d_name;
        if (n.size() > 4 &&
            (n.rfind(".elf") == n.size() - 4 || n.rfind(".bin") == n.size() - 4))
          payloads.push_back(dir_path + "/" + n);
      }
      ::closedir(d);
    };
    for (const char *pd : pdirs)
      scan_payload_dir(pd);
    for (const char *kind : {"repo", "local"}) {
      const std::string root = std::string("/data/pldmgr/payloads/") + kind;
      DIR *kd = ::opendir(root.c_str());
      if (!kd)
        continue;
      struct dirent *kde = nullptr;
      while ((kde = ::readdir(kd)) != nullptr) {
        const std::string slot = kde->d_name;
        if (slot.empty() || slot[0] == '.')
          continue;
        scan_payload_dir(root + "/" + slot);
      }
      ::closedir(kd);
    }
    std::sort(payloads.begin(), payloads.end());
    payloads.erase(std::unique(payloads.begin(), payloads.end()), payloads.end());
    std::string json = "{\"ok\":true,\"plugins\":[";
    for (size_t i = 0; i < plugins.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(plugins[i].descriptor.plugin_id) +
              "\",\"name\":\"" + json_escape(plugins[i].descriptor.name) +
              "\",\"running\":" + (plugins[i].running() ? "true" : "false") +
              ",\"enabled\":" + (plugins[i].auto_start() ? "true" : "false") + "}";
    }
    json += "],\"payloads\":[";
    for (size_t i = 0; i < payloads.size(); ++i) {
      if (i > 0)
        json += ",";
      const size_t sl = payloads[i].find_last_of('/');
      const std::string nm = sl == std::string::npos ? payloads[i] : payloads[i].substr(sl + 1);
      json += "{\"path\":\"" + json_escape(payloads[i]) + "\",\"name\":\"" + json_escape(nm) + "\"}";
    }
    json += "],\"sprx\":[";
    const auto sprxs = max::daemon::sprx_plugins::inventory();
    for (size_t i = 0; i < sprxs.size(); ++i) {
      if (i > 0)
        json += ",";
      json += "{\"id\":\"" + json_escape(sprxs[i].id) +
              "\",\"path\":\"" + json_escape(sprxs[i].path) +
              "\",\"enabled\":" + (sprxs[i].enabled ? "true" : "false") +
              ",\"auto_start\":" + (sprxs[i].auto_start ? "true" : "false") +
              ",\"loaded\":" + (sprxs[i].loaded_for_current_target ? "true" : "false") +
              ",\"target\":\"" + json_escape(sprxs[i].target_summary) + "\"}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/audio/push") {
    const uint64_t gen = std::strtoull(query_param(query, "gen").c_str(), nullptr, 10);
    if (content_len == 0 || content_len > 2ULL * 1024ULL * 1024ULL) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid PCM size\"}");
      return;
    }
    std::vector<uint8_t> pcm(static_cast<size_t>(content_len));
    size_t got = 0;
    if (req.size() > body_off) {
      got = std::min<size_t>(req.size() - body_off, pcm.size());
      std::memcpy(pcm.data(), req.data() + body_off, got);
    }
    while (got < pcm.size()) {
      const ssize_t n = recv(fd, pcm.data() + got, pcm.size() - got, 0);
      if (n <= 0)
        break;
      got += static_cast<size_t>(n);
    }
    const bool ok = (got == pcm.size()) &&
                    max::daemon::remote_audio::push_pcm(gen, pcm.data(), pcm.size());
    send_json(fd, 200, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/audio/cover") {
    constexpr size_t kMaxCoverBytes = 2u * 1024u * 1024u;
    if (content_len > kMaxCoverBytes) {
      send_json(fd, 413, "{\"ok\":false,\"error\":\"Cover too large\"}");
      return;
    }
    std::vector<uint8_t> img(static_cast<size_t>(content_len));
    size_t got = 0;
    if (req.size() > body_off) {
      got = std::min<size_t>(req.size() - body_off, img.size());
      std::memcpy(img.data(), req.data() + body_off, got);
    }
    while (got < img.size()) {
      const ssize_t n = recv(fd, img.data() + got, img.size() - got, 0);
      if (n <= 0)
        break;
      got += static_cast<size_t>(n);
    }
    if (got != img.size()) {
      send_json(fd, 400, "{\"ok\":false}");
      return;
    }
    now_playing_set_cover(img);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/upload_chunk") {
    std::string dir = query_param(query, "dir");
    const std::string rel = query_param(query, "rel");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    if (!is_safe_abs_path(dir) || rel.empty() ||
        rel.find("..") != std::string::npos || rel.front() == '/') {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const uint64_t offset =
        std::strtoull(query_param(query, "offset").c_str(), nullptr, 10);
    const uint64_t total =
        std::strtoull(query_param(query, "total").c_str(), nullptr, 10);
    if (offset == 0 && total > 0) {
      struct statvfs sv {};
      if (::statvfs(dir.c_str(), &sv) == 0) {
        const uint64_t avail =
            static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
        if (avail < total) {
          send_json(fd, 507,
                    "{\"ok\":false,\"message\":\"Insufficient storage space on target drive\"}");
          return;
        }
      }
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + rel;
    for (size_t i = dir.size() + 1; i < dest.size(); ++i) {
      if (dest[i] == '/')
        (void)::mkdir(dest.substr(0, i).c_str(), 0777);
    }
    const int ufd = ::open(dest.c_str(), O_RDWR | O_CREAT, 0666);
    if (ufd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to open target file\"}");
      return;
    }
    if (offset == 0 && ::ftruncate(ufd, 0) != 0) {
      ::close(ufd);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Truncate failed\"}");
      return;
    }
    if (::lseek(ufd, static_cast<off_t>(offset), SEEK_SET) < 0) {
      ::close(ufd);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Seek failed\"}");
      return;
    }
    uint64_t got = 0;
    if (req.size() > body_off) {
      const size_t avail = std::min<size_t>(req.size() - body_off, content_len);
      if (!write_all_fd(ufd, req.data() + body_off, avail)) {
        ::close(ufd);
        send_json(fd, 500, "{\"ok\":false,\"message\":\"Write failed\"}");
        return;
      }
      got += avail;
    }
    std::vector<char> buf(kIoBufBytes);
    while (got < content_len) {
      const size_t want = static_cast<size_t>(
          std::min<uint64_t>(buf.size(), content_len - got));
      const ssize_t n = recv(fd, buf.data(), want, 0);
      if (n <= 0 || !write_all_fd(ufd, buf.data(), static_cast<size_t>(n))) {
        ::close(ufd);
        send_json(fd, 500, "{\"ok\":false,\"message\":\"Chunk stream failed\"}");
        return;
      }
      got += static_cast<uint64_t>(n);
    }
    if (total > 0 && offset + got >= total)
      (void)::fsync(ufd);
    if (::close(ufd) != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Close/flush failed\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"written\":" + std::to_string(got) + "}");
    return;
  }
  if (method == "POST" && path == "/api/fs/upload") {
    std::string dir = query_param(query, "dir");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    const std::string name = sanitize_file_name(query_param(query, "name"));
    if (!is_safe_abs_path(dir)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid directory\"}");
      return;
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + name;
    if (!stream_upload_to_file(fd, req, body_off, content_len, dest)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Upload failed\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Uploaded " + json_escape(name) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/speedtest_ul") {
    if (content_len == 0 || content_len > 64ULL * 1024ULL * 1024ULL) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid upload size\"}");
      return;
    }
    uint64_t got = 0;
    if (req.size() > body_off) {
      const size_t avail = req.size() - body_off;
      got += std::min<uint64_t>(avail, content_len);
    }
    std::vector<char> discard(kIoBufBytes);
    while (got < content_len) {
      const size_t want = static_cast<size_t>(std::min<uint64_t>(discard.size(), content_len - got));
      const ssize_t n = recv(fd, discard.data(), want, 0);
      if (n <= 0) break;
      got += static_cast<uint64_t>(n);
    }
    send_json(fd, 200, "{\"ok\":true,\"bytes\":" + std::to_string(got) + "}");
    return;
  }
  if (method == "POST" && path == "/api/games/set_art") {
    const std::string tid = query_param(query, "tid");
    const std::string kind = query_param(query, "kind");
    if (!is_valid_tid(tid) || (kind != "icon0" && kind != "pic1")) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid tid or kind\"}");
      return;
    }
    if (content_len == 0 || content_len > 16ULL * 1024ULL * 1024ULL) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid image size (1 B - 16 MB)\"}");
      return;
    }
    const std::string dir = "/user/appmeta/" + tid;
    struct stat st {};
    if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game appmeta not found\"}");
      return;
    }
    const std::string dst = dir + "/" + kind + ".png";
    const std::string bak = dst + ".bak";
    if (::stat(dst.c_str(), &st) == 0 && ::stat(bak.c_str(), &st) != 0) {
      (void)copy_recursive(dst, bak, false, false);
    }
    if (!stream_upload_to_file(fd, req, body_off, content_len, dst)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to save art\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Updated " + kind + ".png\"}");
    return;
  }
  if (method == "POST" && path == "/api/upload") {
    const std::string name = sanitize_pkg_name(query_param(query, "name"));
    const bool do_install = query_param(query, "install") != "0";
    std::string target_dir = query_param(query, "dir");
    while (target_dir.size() > 1 && target_dir.back() == '/')
      target_dir.pop_back();
    if (target_dir.empty() || !is_safe_abs_path(target_dir))
      target_dir = kPkgStageDir;
    if (target_dir == kPkgStageDir)
      (void)mkdir(kPkgStageDir, 0777);
    if (content_len > 0) {
      struct statvfs sv {};
      if (statvfs(target_dir.c_str(), &sv) == 0) {
        const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
        if (content_len > avail) {
          send_json(fd, 507, "{\"ok\":false,\"message\":\"Not enough free space in target drive\"}");
          return;
        }
      }
    }
    const std::string dest = (target_dir == "/" ? "/" : target_dir + "/") + name;
    if (!stream_upload_to_file(fd, req, body_off, content_len, dest)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Upload incomplete\"}");
      return;
    }
    bool installed = false;
    if (do_install) {
      installed = max::daemon::install_pkg({dest, {}, 0, false}).status ==
                  max::daemon::PkgInstallStatus::Started;
    }
    send_json(fd, 200,
              installed ? "{\"ok\":true,\"message\":\"Uploaded & install started!\"}"
                        : ("{\"ok\":true,\"message\":\"Uploaded to " + json_escape(target_dir) + "\"}"));
    return;
  }

  std::string body;
  if (req.size() > body_off)
    body.assign(req.data() + body_off, req.size() - body_off);
  while (body.size() < content_len && body.size() < kMaxApiBodyBytes) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(sizeof(tmp), content_len - body.size()));
    const ssize_t n = recv(fd, tmp, want, 0);
    if (n <= 0)
      break;
    body.append(tmp, static_cast<size_t>(n));
  }

      if (method == "GET" && path == "/api/klog/tail") {
    uint64_t since = 0;
    const std::string sq = query_param(query, "since");
    if (!sq.empty())
      since = std::strtoull(sq.c_str(), nullptr, 10);
    uint64_t out_seq = since;
    const std::string txt = max::daemon::klog::tail(since, 65536, out_seq);
    std::string j = "{\"ok\":true,\"klog_open\":";
    j += max::daemon::klog::is_klog_open() ? "true" : "false";
    j += ",\"tcp_enabled\":";
    j += max::daemon::klog::is_tcp_enabled() ? "true" : "false";
    j += ",\"seq\":" + std::to_string(out_seq) + ",\"text\":\"" +
         json_escape(txt) + "\"}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/klog/tcp") {
    bool en = false;
    if (!extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing enabled\"}");
      return;
    }
    max::daemon::klog::set_tcp_enabled(en);
    (void)update_settings_kv({{"logging.klog_server_enabled", en ? "1" : "0"}});
    send_json(fd, 200, en ? "{\"ok\":true,\"tcp_enabled\":true}" : "{\"ok\":true,\"tcp_enabled\":false}");
    return;
  }
  if (method == "GET" && path == "/api/gdrive/status") {
    send_json(fd, 200, max::daemon::gdrive::status_json());
    return;
  }
  if (method == "POST" && path == "/api/gdrive/config") {
    std::string cid, csec, msg;
    (void)extract_json_string(body, "client_id", cid);
    (void)extract_json_string(body, "client_secret", csec);
    const bool ok = max::daemon::gdrive::save_config(cid, csec, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/auto_sync") {
    bool enabled = false;
    int interval_min = 10;
    std::string msg;
    (void)extract_json_bool(body, "enabled", enabled);
    (void)extract_json_int(body, "interval_min", interval_min);
    const bool ok = max::daemon::gdrive::set_auto_sync(enabled, interval_min, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/auth") {
    std::string out_json, err;
    if (max::daemon::gdrive::start_device_auth(out_json, err)) {
      send_json(fd, 200, out_json);
    } else {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/gdrive/disconnect") {
    std::string msg;
    const bool ok = max::daemon::gdrive::disconnect(msg);
    send_json(fd, 200,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/gdrive/files") {
    std::string files_json, err;
    if (max::daemon::gdrive::list_backups_json(files_json, err)) {
      if (!files_json.empty() && files_json.front() == '{') {
        send_json(fd, 200, "{\"ok\":true," + files_json.substr(1));
      } else {
        send_json(fd, 200, "{\"ok\":true,\"files\":[]}");
      }
    } else {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/gdrive/backup") {
    std::string uid, tid, msg;
    (void)extract_json_string(body, "uid", uid);
    (void)extract_json_string(body, "tid", tid);
    auto valid_tok = [](const std::string &s) {
      return !s.empty() && s.find('/') == std::string::npos &&
             s.find("..") == std::string::npos;
    };
    if (!valid_tok(uid) || !valid_tok(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid or tid\"}");
      return;
    }
    const std::string p_prospero = "/user/home/" + uid + "/savedata_prospero/" + tid;
    const std::string p_prospero_meta = "/user/home/" + uid + "/savedata_prospero_meta/" + tid;
    const std::string p_ps4 = "/user/home/" + uid + "/savedata/" + tid;
    auto is_dir = [](const std::string &p) {
      struct stat pst {};
      return ::stat(p.c_str(), &pst) == 0 && S_ISDIR(pst.st_mode);
    };
    const std::string src_dir = is_dir(p_prospero)
                                    ? p_prospero
                                    : (is_dir(p_prospero_meta) ? p_prospero_meta : p_ps4);
    const std::string archive =
        tid + "_" + uid + "_" + std::to_string(static_cast<long long>(std::time(nullptr))) + ".tar";
    const bool ok = max::daemon::gdrive::backup_dir(src_dir, archive, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/gdrive/restore") {
    std::string file_id, uid, tid, msg;
    (void)extract_json_string(body, "file_id", file_id);
    (void)extract_json_string(body, "uid", uid);
    (void)extract_json_string(body, "tid", tid);
    auto valid_tok = [](const std::string &s) {
      return !s.empty() && s.find('/') == std::string::npos &&
             s.find("..") == std::string::npos;
    };
    if (file_id.empty() || !valid_tok(uid) || !valid_tok(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid file_id, uid, or tid\"}");
      return;
    }
    const std::string dest_dir =
        (tid.rfind("PPSA", 0) == 0)
            ? ("/user/home/" + uid + "/savedata_prospero/" + tid)
            : ("/user/home/" + uid + "/savedata/" + tid);
    const bool ok = max::daemon::gdrive::restore_backup(file_id, dest_dir, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/saves/profiles") {
    std::string j = "{\"ok\":true,\"profiles\":[";
    bool first = true;
    DIR *d = ::opendir("/user/home");
    if (d) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.')
          continue;
        const std::string full = std::string("/user/home/") + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
          if (!first) j += ",";
          first = false;
          j += "\"" + json_escape(de->d_name) + "\"";
        }
      }
      ::closedir(d);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/saves/copy_profile") {
    std::string src_uid, dst_uid, tid;
    if (!extract_json_string(body, "src_uid", src_uid) ||
        !extract_json_string(body, "dst_uid", dst_uid) ||
        !extract_json_string(body, "tid", tid) ||
        !is_safe_segment(src_uid) || !is_safe_segment(dst_uid) ||
        !is_valid_tid(tid) || src_uid == dst_uid) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid profile copy parameters\"}");
      return;
    }
    const std::string src_sd = "/user/home/" + src_uid + "/savedata/" + tid;
    const std::string src_md = "/user/home/" + src_uid + "/savedata_meta/" + tid;
    struct stat st {};
    if (::stat(src_sd.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Source savedata not found\"}");
      return;
    }
    const std::string dst_sd = "/user/home/" + dst_uid + "/savedata/" + tid;
    const std::string dst_md = "/user/home/" + dst_uid + "/savedata_meta/" + tid;
    if (::stat(dst_sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      const std::string snap = "/data/MaxHEN/backups/savedata/.pre_copy/" + dst_uid + "/savedata/" + tid;
      mkdirs_for_parent(snap);
      (void)copy_recursive(dst_sd, snap, true, false);
    }
    mkdirs_for_parent(dst_sd);
    std::vector<FsTaskItem> items;
    items.push_back({src_sd, dst_sd});
    if (::stat(src_md.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      mkdirs_for_parent(dst_md);
      items.push_back({src_md, dst_md});
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "GET" && path == "/api/mem/status") {
    std::string tid;
    int appid = 0;
    const bool has_game = get_running_app_tid(tid, appid);
    const int gpid = has_game ? get_game_pid() : -1;
    const auto freezes = max::daemon::mem_scan::list_freezes();
    std::string j = "{\"ok\":true,\"pid\":" + std::to_string(gpid) +
                    ",\"title_id\":\"" + json_escape(tid) + "\",\"freezes\":[";
    for (size_t i = 0; i < freezes.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx",
                    static_cast<unsigned long long>(freezes[i].addr));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"type\":\"" +
           max::daemon::mem_scan::value_type_name(freezes[i].type) +
           "\",\"value\":\"" + json_escape(freezes[i].value_str) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/scan") {
    std::string tstr, val;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid type or value\"}");
      return;
    }
    std::string tid;
    int appid = 0;
    if (!get_running_app_tid(tid, appid)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    const int gpid = get_game_pid();
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game PID unavailable\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::initial_scan(gpid, vt, val, hits, total, base, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) +
                    ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/next") {
    std::string cstr, val;
    max::daemon::mem_scan::NextCmp cmp{};
    if (!extract_json_string(body, "cmp", cstr) ||
        !max::daemon::mem_scan::parse_next_cmp(cstr, cmp)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid comparison\"}");
      return;
    }
    (void)extract_json_string(body, "value", val);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::next_scan(gpid, cmp, val, hits, total, base, err)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) + ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }
  if (method == "POST" && path == "/api/mem/write") {
    std::string addr_s, tstr, val;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid parameters\"}");
      return;
    }
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1 || addr == 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::string err;
    if (!max::daemon::mem_scan::write_value(gpid, addr, vt, val, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/mem/freeze") {
    std::string addr_s, tstr, val;
    bool en = false;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_bool(body, "enable", en) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid freeze parameters\"}");
      return;
    }
    (void)extract_json_string(body, "value", val);
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    max::daemon::mem_scan::set_freeze(gpid, addr, vt, val, en);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/mem/export") {
    std::string addr_s, tstr, val, cname;
    max::daemon::mem_scan::ValueType vt{};
    if (!extract_json_string(body, "addr", addr_s) ||
        !extract_json_string(body, "type", tstr) ||
        !extract_json_string(body, "value", val) ||
        !max::daemon::mem_scan::parse_value_type(tstr, vt)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid export parameters\"}");
      return;
    }
    (void)extract_json_string(body, "name", cname);
    const uint64_t addr = std::strtoull(addr_s.c_str(), nullptr, 0);
    std::string tid;
    int appid = 0;
    if (!get_running_app_tid(tid, appid)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::string out_path, err;
    if (!max::daemon::mem_scan::export_cheat_json(tid, "01.00", cname, addr, vt, val, out_path, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(out_path) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/system/check_update") {
    std::string out;
    if (!IPC_Client::get_instance(true).check_update(out)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Update check failed\"}");
      return;
    }
    send_json(fd, 200, out.empty() ? "{\"ok\":false}" : out);
    return;
  }
  if (method == "POST" && path == "/api/system/sync_clock") {
    static constexpr const char *kNtpServers[] = {"216.239.35.0", "216.239.35.4"};
    int64_t unix_sec = 0;
    for (const char *srv : kNtpServers) {
      const int s = ::socket(AF_INET, SOCK_DGRAM, 0);
      if (s < 0)
        continue;
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_port = htons(123);
      uint8_t pkt[48]{};
      pkt[0] = 0x1b;
      bool ok = (::inet_pton(AF_INET, srv, &addr.sin_addr) == 1) &&
                (::sendto(s, pkt, sizeof(pkt), 0,
                          reinterpret_cast<const sockaddr *>(&addr),
                          sizeof(addr)) == static_cast<ssize_t>(sizeof(pkt)));
      struct pollfd pfd{s, POLLIN, 0};
      ok = ok && (::poll(&pfd, 1, 2000) == 1) &&
           (::recv(s, pkt, sizeof(pkt), 0) == static_cast<ssize_t>(sizeof(pkt)));
      ::close(s);
      if (ok && (pkt[0] & 7) == 4 && pkt[1] != 0) {
        const uint32_t stamp = (static_cast<uint32_t>(pkt[40]) << 24) |
                               (static_cast<uint32_t>(pkt[41]) << 16) |
                               (static_cast<uint32_t>(pkt[42]) << 8) |
                               static_cast<uint32_t>(pkt[43]);
        const int64_t sec = static_cast<int64_t>(stamp) - 2208988800LL;
        if (sec > 1700000000LL) {
          unix_sec = sec;
          break;
        }
      }
    }
    if (unix_sec <= 0) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"NTP time server unreachable\"}");
      return;
    }
    struct timeval tv {};
    tv.tv_sec = static_cast<time_t>(unix_sec);
    tv.tv_usec = 0;
    if (::settimeofday(&tv, nullptr) != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"settimeofday failed\"}");
      return;
    }
    char utc[64]{};
    const time_t t = static_cast<time_t>(unix_sec);
    struct tm tm_utc {};
    (void)::gmtime_r(&t, &tm_utc);
    std::snprintf(utc, sizeof(utc), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    send_json(fd, 200, "{\"ok\":true,\"unix\":" + std::to_string(unix_sec) + ",\"utc\":\"" + std::string(utc) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/eject_disc") {
    const int cfd = ::open("/dev/cd0", O_RDONLY | O_NONBLOCK);
    if (cfd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Could not open /dev/cd0\"}");
      return;
    }
    constexpr unsigned long kCdIocEject = 0x20006318UL;
    const int rc = ::ioctl(cfd, kCdIocEject);
    ::close(cfd);
    if (rc != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Disc eject ioctl failed\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/apply_update") {
    const char *kUpdPath = "/data/MaxHEN/updates/MaxHEN.elf";
    struct stat st {};
    if (::stat(kUpdPath, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        st.st_size > 64 * 1024 * 1024) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No staged MaxHEN.elf update found\"}");
      return;
    }
    const int ufd = ::open(kUpdPath, O_RDONLY);
    if (ufd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot open staged update\"}");
      return;
    }
    std::vector<uint8_t> elf(static_cast<size_t>(st.st_size));
    const bool read_ok = read_at(ufd, 0, elf.data(), elf.size());
    ::close(ufd);
    if (!read_ok) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to read staged update\"}");
      return;
    }
    if (!elfldr_remote_available()) {
      send_json(fd, 503, "{\"ok\":false,\"message\":\"ELF loader on :9021 is not available\"}");
      return;
    }
    if (!elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, elf.data(), elf.size())) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to send update ELF to :9021\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/download_update") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing url\"}");
      return;
    }
    std::string out;
    if (!IPC_Client::get_instance(true).download_update(url, out)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Update download failed\"}");
      return;
    }
    send_json(fd, 200, out.empty() ? "{\"ok\":false}" : out);
    return;
  }
  if (method == "POST" && path == "/api/remote/list") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// LAN share URLs are supported\"}");
      return;
    }
    if (url.back() != '/') {
      const size_t sl = url.find_last_of('/');
      if (sl == std::string::npos || url.find('.', sl) == std::string::npos)
        url += '/';
    }
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string tmp_p = "/data/MaxHEN/tmp/remote_dir.html";
    std::string err;
    if (!download_http_pkg(url, tmp_p, err, false)) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string html;
    struct stat st {};
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 512 * 1024) {
      const int hfd = ::open(tmp_p.c_str(), O_RDONLY);
      if (hfd >= 0) {
        html.resize(static_cast<size_t>(st.st_size));
        if (!html.empty() && !read_at(hfd, 0, html.data(), html.size()))
          html.clear();
        ::close(hfd);
      }
    }
    (void)::unlink(tmp_p.c_str());
    std::string j = "{\"ok\":true,\"url\":\"" + json_escape(url) + "\",\"entries\":[";
    bool first = true;
    size_t pos = 0;
    int count = 0;
    while (count < 300) {
      const size_t hp = html.find("href=\"", pos);
      if (hp == std::string::npos) break;
      const size_t q2 = html.find('"', hp + 6);
      if (q2 == std::string::npos) break;
      std::string href = html.substr(hp + 6, q2 - (hp + 6));
      pos = q2 + 1;
      if (href.empty() || href[0] == '?' || href[0] == '#' || href == "../" || href == "./" || href == "/")
        continue;
      const bool is_dir = (href.back() == '/');
      std::string full_url = href;
      if (href.rfind("http://", 0) != 0) {
        if (href[0] == '/') {
          const size_t host_end = url.find('/', 7);
          full_url = (host_end == std::string::npos ? url : url.substr(0, host_end)) + href;
        } else {
          full_url = url + href;
        }
      }
      if (!first) j += ",";
      first = false;
      ++count;
      j += "{\"name\":\"" + json_escape(href) + "\",\"url\":\"" +
           json_escape(full_url) + "\",\"is_dir\":" +
           (is_dir ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/install-url") {
    std::string url;
    if (!extract_json_string(body, "url", url)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing url\"}");
      return;
    }
    if (url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// local network URLs are supported\"}");
      return;
    }
    bool do_install = true;
    (void)extract_json_bool(body, "install", do_install);
    if (do_install) {
      const bool ok = max::daemon::install_pkg({url, {}, 0, false}).status ==
                      max::daemon::PkgInstallStatus::Started;
      send_json(fd, ok ? 200 : 500,
                ok ? "{\"ok\":true,\"async\":false,\"message\":\"Background install started (check Notifications)\"}"
                   : "{\"ok\":false,\"message\":\"Install failed or ShellUI bridge offline\"}");
      return;
    }
    const size_t sl = url.find_last_of('/');
    const std::string name = sanitize_pkg_name(
        sl == std::string::npos ? "remote.pkg" : url.substr(sl + 1));
    const std::string dest = std::string(kPkgStageDir) + "/" + name;
    (void)mkdir(kPkgStageDir, 0777);
    int st_code = 200;
    std::string err;
    if (!start_fs_task("url_dl", true, {{url, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true,\"message\":\"Downloading in background\"}");
    return;
  }

  if (method == "POST" && path == "/api/pkg/stream_init") {
    std::string name, content_id;
    uint64_t sz = 0;
    if (!extract_json_string(body, "name", name) || name.empty() ||
        !extract_json_u64(body, "size", sz) || sz == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing PKG name or size\"}");
      return;
    }
    (void)extract_json_string(body, "content_id", content_id);
    const std::string clean_name = sanitize_pkg_name(name);
    if (clean_name.size() < 5) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid PKG filename\"}");
      return;
    }
    {
      std::string upper = clean_name;
      for (char &c : upper)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      if (upper.find("PATCH") == std::string::npos &&
          upper.find("UPDATE") == std::string::npos &&
          upper.find("DLC") == std::string::npos) {
        std::string tid;
        for (const char *pfx : {"PPSA", "CUSA"}) {
          const size_t p = upper.find(pfx);
          if (p != std::string::npos && p + 9 <= upper.size()) {
            const std::string cand = upper.substr(p, 9);
            if (is_valid_tid(cand)) { tid = cand; break; }
          }
        }
        if (!tid.empty()) {
          for (const char *base : {"/user/app/", "/mnt/ext0/user/app/", "/mnt/ext1/user/app/"}) {
            struct stat ast {};
            if (::stat((std::string(base) + tid).c_str(), &ast) == 0 && S_ISDIR(ast.st_mode)) {
              send_json(fd, 409,
                        "{\"ok\":false,\"already_installed\":true,\"tid\":\"" +
                            json_escape(tid) +
                            "\",\"message\":\"Already installed (" +
                            json_escape(tid) + ")\"}");
              return;
            }
          }
        }
      }
    }
    auto sess = std::make_shared<PkgStreamSession>();
    sess->id = "s" + std::to_string(g_pkg_stream_seq.fetch_add(1, std::memory_order_relaxed)) +
               "_" + std::to_string(static_cast<long long>(std::time(nullptr)));
    sess->name = clean_name;
    sess->size = sz;
    sess->last_activity = std::time(nullptr);
    {
      std::lock_guard<std::mutex> lk(g_pkg_streams_mu);
      const std::time_t now = std::time(nullptr);
      for (auto it = g_pkg_streams.begin(); it != g_pkg_streams.end();) {
        if (!it->second->active || (now - it->second->last_activity) > 1800)
          it = g_pkg_streams.erase(it);
        else
          ++it;
      }
      g_pkg_streams[sess->id] = sess;
    }
    const std::string url = "http://127.0.0.1:" + std::to_string(kDefaultPort) +
                            "/api/pkg/stream/" + sess->id + "/" + url_encode(clean_name);
    // Return stream session ID immediately so the browser starts polling
    // /api/pkg/stream_next before AppInstUtil issues its synchronous HEAD/GET.
    send_json(fd, 200, "{\"ok\":true,\"id\":\"" + json_escape(sess->id) + "\"}");
    std::thread([url, content_id, sz, sess]() {
      usleep(120000);
      const bool ok =
          max::daemon::install_pkg({url, content_id, sz, false}).status ==
          max::daemon::PkgInstallStatus::Started;
      if (!ok) {
        std::lock_guard<std::mutex> lk(sess->mu);
        sess->active = false;
        sess->cv.notify_all();
      }
    }).detach();
    return;
  }

  if (method == "GET" && path == "/api/pkg/stream_next") {
    const std::string sid = query_param(query, "id");
    auto sess = find_pkg_stream(sid);
    if (!sess) {
      send_json(fd, 404, "{\"ok\":false,\"stopped\":true}");
      return;
    }
    std::shared_ptr<PkgStreamReq> req_obj;
    bool stopped = false;
    {
      std::unique_lock<std::mutex> lk(sess->mu);
      sess->last_activity = std::time(nullptr);
      sess->cv.wait_for(lk, std::chrono::milliseconds(1500), [&]() {
        return !sess->active || !sess->pending_q.empty();
      });
      if (!sess->active) {
        stopped = true;
      } else if (!sess->pending_q.empty()) {
        const uint64_t rid = sess->pending_q.front();
        sess->pending_q.pop_front();
        auto it = sess->reqs.find(rid);
        if (it != sess->reqs.end())
          req_obj = it->second;
      }
    }
    if (stopped) {
      send_json(fd, 200, "{\"ok\":false,\"stopped\":true}");
      return;
    }
    if (!req_obj) {
      send_json(fd, 200, "{\"ok\":true,\"idle\":true}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"req_id\":" + std::to_string(req_obj->id) +
                  ",\"offset\":" + std::to_string(req_obj->offset) +
                  ",\"length\":" + std::to_string(req_obj->length) + "}");
    return;
  }

  if (method == "POST" && path == "/api/pkg/stream_data") {
    const std::string sid = query_param(query, "id");
    const uint64_t rid = std::strtoull(query_param(query, "req_id").c_str(), nullptr, 10);
    auto sess = find_pkg_stream(sid);
    if (!sess) {
      send_json(fd, 404, "{\"ok\":false}");
      return;
    }
    std::lock_guard<std::mutex> lk(sess->mu);
    sess->last_activity = std::time(nullptr);
    auto it = sess->reqs.find(rid);
    if (it != sess->reqs.end()) {
      it->second->data = body;
      it->second->done = true;
      sess->cv.notify_all();
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/api/pkg/stream_stop") {
    const std::string sid = query_param(query, "id");
    auto sess = find_pkg_stream(sid);
    if (sess) {
      std::lock_guard<std::mutex> lk(sess->mu);
      sess->active = false;
      sess->cv.notify_all();
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if ((method == "HEAD" || method == "GET") &&
      path.rfind("/api/pkg/stream/", 0) == 0) {
    const std::string_view rest = path.substr(16);
    const size_t sl = rest.find('/');
    const std::string sid(sl == std::string_view::npos ? rest : rest.substr(0, sl));
    auto sess = find_pkg_stream(sid);
    if (!sess) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Stream session not found\"}");
      return;
    }
    const uint64_t total = sess->size;
    uint64_t start = 0;
    uint64_t end = total > 0 ? (total - 1) : 0;
    bool has_range = false;
    size_t rp = hdr_view.find("\r\nRange:");
    if (rp == std::string_view::npos) rp = hdr_view.find("\r\nrange:");
    if (rp != std::string_view::npos) {
      size_t vs = rp + 8;
      while (vs < hdr_view.size() && hdr_view[vs] == ' ') ++vs;
      const size_t ve = hdr_view.find("\r\n", vs);
      const std::string rstr(ve == std::string_view::npos
                                 ? hdr_view.substr(vs)
                                 : hdr_view.substr(vs, ve - vs));
      if (rstr.rfind("bytes=", 0) == 0) {
        const std::string spec = rstr.substr(6);
        const size_t dash = spec.find('-');
        if (dash != std::string::npos) {
          has_range = true;
          if (dash > 0)
            start = std::strtoull(spec.substr(0, dash).c_str(), nullptr, 10);
          if (dash + 1 < spec.size()) {
            const uint64_t req_end =
                std::strtoull(spec.substr(dash + 1).c_str(), nullptr, 10);
            if (req_end < end) end = req_end;
          }
        }
      }
    }
    if (start >= total || end < start) {
      const char resp416[] = "HTTP/1.1 416 Range Not Satisfiable\r\nConnection: close\r\n\r\n";
      (void)write_all_fd(fd, resp416, sizeof(resp416) - 1);
      return;
    }
    const uint64_t span = (end - start) + 1;
    char hbuf[512]{};
    const int hlen = has_range
        ? std::snprintf(
              hbuf, sizeof(hbuf),
              "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
              "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
              "Content-Length: %llu\r\nConnection: close\r\n\r\n",
              static_cast<unsigned long long>(start),
              static_cast<unsigned long long>(end),
              static_cast<unsigned long long>(total),
              static_cast<unsigned long long>(span))
        : std::snprintf(
              hbuf, sizeof(hbuf),
              "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
              "Accept-Ranges: bytes\r\nContent-Length: %llu\r\nConnection: close\r\n\r\n",
              static_cast<unsigned long long>(span));
    if (hlen <= 0 || !write_all_fd(fd, hbuf, static_cast<size_t>(hlen)))
      return;
    if (method == "HEAD")
      return;

    constexpr uint64_t kStreamChunk = 1024ULL * 1024ULL;
    uint64_t cur = start;
    while (cur <= end) {
      const uint64_t want = std::min<uint64_t>(kStreamChunk, (end - cur) + 1);
      auto req_obj = std::make_shared<PkgStreamReq>();
      {
        std::lock_guard<std::mutex> lk(sess->mu);
        if (!sess->active)
          return;
        req_obj->id = sess->next_req_id++;
        req_obj->offset = cur;
        req_obj->length = want;
        sess->reqs[req_obj->id] = req_obj;
        sess->pending_q.push_back(req_obj->id);
        sess->last_activity = std::time(nullptr);
        sess->cv.notify_all();
      }
      bool ok_chunk = false;
      {
        std::unique_lock<std::mutex> lk(sess->mu);
        ok_chunk = sess->cv.wait_for(lk, std::chrono::seconds(25), [&]() {
          return !sess->active || req_obj->done;
        });
        sess->reqs.erase(req_obj->id);
        if (!sess->active)
          ok_chunk = false;
      }
      if (!ok_chunk || req_obj->data.size() != want ||
          !write_all_fd(fd, req_obj->data.data(), req_obj->data.size())) {
        return;
      }
      cur += want;
    }
    return;
  }

  if (method == "POST" && path == "/api/pkgs/install") {
    std::string pkg_path;
    if (!extract_json_string(body, "path", pkg_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing path\"}");
      return;
    }
    if (pkg_path.rfind("/user/data/", 0) == 0) {
      pkg_path = "/data/" + pkg_path.substr(11);
    }
    if (pkg_path.find("..") != std::string::npos ||
        (pkg_path.rfind("/data/", 0) != 0 && pkg_path.rfind("/mnt/", 0) != 0)) {
      send_json(fd, 400,
                "{\"ok\":false,\"message\":\"PKG must be in /data, /user/data, or /mnt/*\"}");
      return;
    }
    bool force_reinstall = false;
    (void)extract_json_bool(body, "force", force_reinstall);
    const auto inst_res =
        max::daemon::install_pkg({pkg_path, {}, 0, force_reinstall});
    if (inst_res.status == max::daemon::PkgInstallStatus::AlreadyInstalled) {
      send_json(fd, 409,
                "{\"ok\":false,\"already_installed\":true,\"tid\":\"" +
                    json_escape(inst_res.title_id) +
                    "\",\"message\":\"Already installed (" +
                    json_escape(inst_res.title_id) + ")\"}");
      return;
    }
    if (inst_res.status == max::daemon::PkgInstallStatus::NotFound) {
      send_json(fd, 404,
                "{\"ok\":false,\"message\":\"PKG file not found: " +
                    json_escape(pkg_path) + "\"}");
      return;
    }
    const bool ok = (inst_res.status == max::daemon::PkgInstallStatus::Started);
    if (ok && g_settings.snapshot().pkg_delete_after &&
        pkg_path.rfind(std::string(kPkgStageDir) + "/", 0) == 0 &&
        pkg_path.find("..") == std::string::npos) {
      (void)::unlink(pkg_path.c_str());
    }
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"message\":\"Install started\"}"
                 : "{\"ok\":false,\"message\":\"" +
                       json_escape(inst_res.message) + "\"}");
    return;
  }

  if (method == "POST" && path == "/api/pkgs/delete") {
    std::string pkg_path;
    if (!extract_json_string(body, "path", pkg_path) ||
        pkg_path.rfind(std::string(kPkgStageDir) + "/", 0) != 0 ||
        pkg_path.find("..") != std::string::npos) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const bool ok = (::unlink(pkg_path.c_str()) == 0);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }

  if (method == "POST" && path == "/api/audio/control") {
    std::string cmd;
    (void)extract_json_string(body, "cmd", cmd);
    if (cmd == "start") {
      std::string title, artist, album;
      (void)extract_json_string(body, "title", title);
      (void)extract_json_string(body, "artist", artist);
      (void)extract_json_string(body, "album", album);
      uint64_t gen = 1;
      if (const size_t gp = body.find("\"gen\":"); gp != std::string::npos)
        gen = std::strtoull(body.c_str() + gp + 6, nullptr, 10);
      auto clean_line = [](std::string s) {
        for (char &c : s) {
          if (c == '\n' || c == '\r')
            c = ' ';
        }
        return s;
      };
      now_playing_set_meta(clean_line(title), clean_line(artist),
                           clean_line(album));
      max::daemon::remote_audio::start(gen, title);
    } else if (cmd == "pause") {
      max::daemon::remote_audio::pause();
    } else if (cmd == "resume") {
      max::daemon::remote_audio::resume();
    } else if (cmd == "stop") {
      now_playing_clear();
      max::daemon::remote_audio::stop();
    } else if (cmd == "bgm_mute") {
      bool muted = false;
      (void)extract_json_bool(body, "muted", muted);
      const int s = ::socket(AF_INET, SOCK_STREAM, 0);
      if (s >= 0) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(9081);
        if (::connect(s, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) ==
            0) {
          struct {
            uint32_t magic;
            uint32_t cmd;
            uint32_t len;
            int32_t val;
          } pkt{0x4D584155u, 4u, 4u, muted ? 1 : 0};
          (void)::send(s, &pkt, sizeof(pkt), 0);
        }
        ::close(s);
      }
    } else if (cmd == "volume") {
      int vol = 85;
      if (const size_t vp = body.find("\"volume\":"); vp != std::string::npos)
        vol = std::atoi(body.c_str() + vp + 9);
      max::daemon::remote_audio::set_volume(vol);
    }
    const auto st = max::daemon::remote_audio::status();
    send_json(fd, 200,
              std::string("{\"ok\":") + (st.ready ? "true" : "false") +
                  ",\"error\":\"" + json_escape(st.error) + "\"}");
    return;
  }

  if (method == "POST" && path == "/api/config") {
    bool fan_en = false;
    int fan_t = 65;
    bool fan_ok = true;
    if (extract_json_bool(body, "enable_fan_speed", fan_en) &&
        extract_json_int(body, "fan_threshold", fan_t)) {
      fan_ok = commit_fan_settings(fan_en, fan_t);
    }
    std::vector<max::SettingsKeyValue> kvs;
    bool b = false;
    if (extract_json_bool(body, "force_120hz", b))
      kvs.push_back({"display.force_120hz", b ? "1" : "0"});
    if (extract_json_bool(body, "unlock_hfr_vrr", b))
      kvs.push_back({"display.unlock_hfr_vrr", b ? "1" : "0"});
    if (extract_json_bool(body, "display_tids", b))
      kvs.push_back({"home_screen.show_title_ids", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_enabled", b))
      kvs.push_back({"overlay.enabled", b ? "1" : "0"});
    int iv = 0;
    if (extract_json_int(body, "overlay_offset_x", iv))
      kvs.push_back({"overlay.offset_x", std::to_string(iv)});
    if (extract_json_int(body, "overlay_offset_y", iv))
      kvs.push_back({"overlay.offset_y", std::to_string(iv)});
    if (extract_json_bool(body, "app_jailbreak_enabled", b))
      kvs.push_back({"app_jailbreak.enabled", b ? "1" : "0"});
    if (extract_json_bool(body, "fan_curve_enabled", b))
      kvs.push_back({"cooling.fan_curve_enabled", b ? "1" : "0"});
    std::string sv;
    if (extract_json_string(body, "fan_curve", sv) && !sv.empty())
      kvs.push_back({"cooling.fan_curve", sv});
    if (extract_json_bool(body, "klog_server_enabled", b)) {
      kvs.push_back({"logging.klog_server_enabled", b ? "1" : "0"});
      max::daemon::klog::set_tcp_enabled(b);
    }
    if (extract_json_int(body, "quick_menu_shortcut_opt", iv))
      kvs.push_back({"shortcuts.quick_menu", std::to_string(iv)});
    if (extract_json_bool(body, "overlay_fps", b))
      kvs.push_back({"overlay.show_fps", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_cpu", b))
      kvs.push_back({"overlay.show_cpu", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_gpu", b))
      kvs.push_back({"overlay.show_gpu", b ? "1" : "0"});
    if (extract_json_bool(body, "auto_poweroff_on_freeze", b))
      set_auto_poweroff_on_freeze(b);
    if (extract_json_bool(body, "overlay_ram", b))
      kvs.push_back({"overlay.show_memory", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_fan", b))
      kvs.push_back({"overlay.show_fan_duty", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_ip", b))
      kvs.push_back({"overlay.show_ip_address", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_uptime", b))
      kvs.push_back({"overlay.show_uptime", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_fahrenheit", b))
      kvs.push_back({"overlay.fahrenheit", b ? "1" : "0"});
    if (extract_json_bool(body, "overlay_background", b))
      kvs.push_back({"overlay.background", b ? "1" : "0"});
    if (extract_json_int(body, "overlay_font_size", iv))
      kvs.push_back({"overlay.font_size", max::overlay_font_size_name(iv)});
    if (extract_json_int(body, "overlay_pos", iv))
      kvs.push_back({"overlay.edge", (iv >= 2) ? "bottom" : "top"});
    if (extract_json_int(body, "overlay_align", iv))
      kvs.push_back({"overlay.align", (iv == 0) ? "left" : (iv == 2 ? "right" : "center")});
    if (extract_json_int(body, "overlay_label_r", iv))
      kvs.push_back({"overlay.label_r", std::to_string(iv)});
    if (extract_json_int(body, "overlay_label_g", iv))
      kvs.push_back({"overlay.label_g", std::to_string(iv)});
    if (extract_json_int(body, "overlay_label_b", iv))
      kvs.push_back({"overlay.label_b", std::to_string(iv)});
    if (extract_json_int(body, "overlay_value_r", iv))
      kvs.push_back({"overlay.value_r", std::to_string(iv)});
    if (extract_json_int(body, "overlay_value_g", iv))
      kvs.push_back({"overlay.value_g", std::to_string(iv)});
    if (extract_json_int(body, "overlay_value_b", iv))
      kvs.push_back({"overlay.value_b", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_r", iv))
      kvs.push_back({"overlay.bg_r", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_g", iv))
      kvs.push_back({"overlay.bg_g", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_b", iv))
      kvs.push_back({"overlay.bg_b", std::to_string(iv)});
    if (extract_json_int(body, "overlay_bg_a", iv))
      kvs.push_back({"overlay.bg_a", std::to_string(iv)});
    if (extract_json_bool(body, "pkg_delete_after", b))
      kvs.push_back({"general.pkg_delete_after", b ? "1" : "0"});
    if (extract_json_bool(body, "disc_close_player", b))
      kvs.push_back({"general.disc_close_player", b ? "1" : "0"});
    if (extract_json_bool(body, "disc_eject", b))
      kvs.push_back({"general.disc_eject", b ? "1" : "0"});
    if (extract_json_bool(body, "ntp_auto_sync", b))
      kvs.push_back({"general.ntp_auto_sync", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_binsrv", b))
      kvs.push_back({"services.binsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_ftpsrv", b))
      kvs.push_back({"services.ftpsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_shsrv", b))
      kvs.push_back({"services.shsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_gdbsrv", b))
      kvs.push_back({"services.gdbsrv", b ? "1" : "0"});
    if (extract_json_bool(body, "svc_rpcsrv", b))
      kvs.push_back({"services.rpcsrv", b ? "1" : "0"});
    const bool ok = fan_ok && (kvs.empty() || update_settings_kv(kvs));
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/write") {
    std::string fpath, content;
    if (!extract_json_string(body, "path", fpath) ||
        !extract_json_string(body, "content", content) ||
        !is_safe_abs_path(fpath) || is_protected_root(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path or payload\"}");
      return;
    }
    const int out_fd = ::open(fpath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    bool ok = out_fd >= 0 && write_all_fd(out_fd, content.data(), content.size());
    if (out_fd >= 0 && ::close(out_fd) != 0)
      ok = false;
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/mkdir") {
    std::string dpath;
    if (!extract_json_string(body, "path", dpath) || !is_safe_abs_path(dpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const bool ok = (::mkdir(dpath.c_str(), 0777) == 0);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "GET" && path == "/api/fs/task") {
    pthread_mutex_lock(&g_fs_task.mu);
    const bool active = g_fs_task.active;
    const std::string op = g_fs_task.op;
    const uint64_t done_b = g_fs_task.done_bytes;
    const uint64_t tot_b = g_fs_task.total_bytes;
    const uint64_t done_f = g_fs_task.done_files;
    const uint64_t tot_f = g_fs_task.total_files;
    const std::string cur_f = g_fs_task.current_file;
    const std::string err = g_fs_task.error;
    const bool ok = g_fs_task.ok;
    const uint64_t start_ns = g_fs_task.start_ns;
    pthread_mutex_unlock(&g_fs_task.mu);

    uint64_t speed_bps = 0;
    uint64_t eta_sec = 0;
    if (active && start_ns > 0 && done_b > 0) {
      const uint64_t elapsed_ns = mono_ns() - start_ns;
      if (elapsed_ns > 100000000ULL) {
        speed_bps = (done_b * 1000000000ULL) / elapsed_ns;
        if (speed_bps > 0 && tot_b > done_b)
          eta_sec = (tot_b - done_b) / speed_bps;
      }
    }
    std::string json = "{\"ok\":" + std::string(ok ? "true" : "false") +
                       ",\"active\":" + (active ? "true" : "false") +
                       ",\"op\":\"" + json_escape(op) +
                       "\",\"done_bytes\":" + std::to_string(done_b) +
                       ",\"total_bytes\":" + std::to_string(tot_b) +
                       ",\"done_files\":" + std::to_string(done_f) +
                       ",\"total_files\":" + std::to_string(tot_f) +
                       ",\"speed_bps\":" + std::to_string(speed_bps) +
                       ",\"eta_sec\":" + std::to_string(eta_sec) +
                       ",\"current_file\":\"" + json_escape(cur_f) +
                       "\",\"error\":\"" + json_escape(err) + "\"}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/fs/task/cancel") {
    g_fs_task.cancel.store(true, std::memory_order_release);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/batch") {
    cJSON *root = cJSON_Parse(body.c_str());
    if (!root) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid JSON\"}");
      return;
    }
    const char *op_c = max_cjson::string_item(root, "op");
    const char *conf_c = max_cjson::string_item(root, "conflict");
    const std::string op = op_c ? op_c : "";
    const std::string conflict = conf_c ? conf_c : "ask";
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "items");
    if ((op != "copy" && op != "move" && op != "delete") ||
        !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
      cJSON_Delete(root);
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid batch request\"}");
      return;
    }
    std::vector<FsTaskItem> items;
    std::vector<std::string> conflicts;
    const cJSON *el = nullptr;
    cJSON_ArrayForEach(el, arr) {
      const char *fc = max_cjson::string_item(el, "from");
      const char *tc = max_cjson::string_item(el, "to");
      const std::string from = fc ? fc : "";
      const std::string to = tc ? tc : "";
      if (!is_safe_abs_path(from) ||
          ((op == "delete" || op == "move") && is_protected_root(from))) {
        cJSON_Delete(root);
        send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid source path\"}");
        return;
      }
      if (op != "delete") {
        if (!is_safe_abs_path(to) || is_same_or_subpath(from, to)) {
          cJSON_Delete(root);
          send_json(fd, 400,
                    "{\"ok\":false,\"message\":\"Invalid destination path\"}");
          return;
        }
        if (conflict == "ask" && path_exists(to)) {
          const size_t sl = to.find_last_of('/');
          conflicts.push_back(sl == std::string::npos ? to : to.substr(sl + 1));
        }
      }
      items.push_back({from, to});
    }
    cJSON_Delete(root);

    if (!conflicts.empty()) {
      std::string cj = "{\"ok\":false,\"exists\":true,\"conflicts\":[";
      for (size_t i = 0; i < conflicts.size(); ++i) {
        if (i > 0)
          cj += ",";
        cj += "\"" + json_escape(conflicts[i]) + "\"";
      }
      cj += "]}";
      send_json(fd, 409, cj);
      return;
    }

    pthread_mutex_lock(&g_fs_task.mu);
    if (g_fs_task.active) {
      pthread_mutex_unlock(&g_fs_task.mu);
      send_json(fd, 409,
                "{\"ok\":false,\"message\":\"Another transfer is already running\"}");
      return;
    }
    g_fs_task.active = true;
    g_fs_task.cancel.store(false, std::memory_order_release);
    g_fs_task.op = op;
    g_fs_task.overwrite = (conflict == "overwrite");
    g_fs_task.items = std::move(items);
    g_fs_task.total_bytes = 0;
    g_fs_task.done_bytes = 0;
    g_fs_task.total_files = 0;
    g_fs_task.done_files = 0;
    g_fs_task.current_file.clear();
    g_fs_task.error.clear();
    g_fs_task.ok = true;
    g_fs_task.start_ns = 0;
    pthread_mutex_unlock(&g_fs_task.mu);

    pthread_t wt{};
    if (pthread_create(&wt, nullptr, fs_task_worker, nullptr) != 0) {
      pthread_mutex_lock(&g_fs_task.mu);
      g_fs_task.active = false;
      pthread_mutex_unlock(&g_fs_task.mu);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to start worker\"}");
      return;
    }
    pthread_detach(wt);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/rename") {
    std::string from, to;
    if (!extract_json_string(body, "from", from) ||
        !extract_json_string(body, "to", to) || !is_safe_abs_path(from) ||
        !is_safe_abs_path(to) || is_protected_root(from) ||
        is_same_or_subpath(from, to)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    bool overwrite = true;
    (void)extract_json_bool(body, "overwrite", overwrite);
    if (!overwrite && path_exists(to)) {
      send_json(fd, 409,
                "{\"ok\":false,\"exists\":true,\"message\":\"Destination exists\"}");
      return;
    }
    if (overwrite && path_exists(to))
      (void)remove_recursive(to);
    bool ok = (::rename(from.c_str(), to.c_str()) == 0);
    if (!ok && errno == EXDEV) {
      ok = copy_recursive(from, to, overwrite) && remove_recursive(from);
    }
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/copy") {
    std::string from, to;
    if (!extract_json_string(body, "from", from) ||
        !extract_json_string(body, "to", to) || !is_safe_abs_path(from) ||
        !is_safe_abs_path(to) || is_same_or_subpath(from, to)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    bool overwrite = true;
    (void)extract_json_bool(body, "overwrite", overwrite);
    if (!overwrite && path_exists(to)) {
      send_json(fd, 409,
                "{\"ok\":false,\"exists\":true,\"message\":\"Destination exists\"}");
      return;
    }
    const bool ok = copy_recursive(from, to, overwrite);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/delete") {
    std::string fpath;
    if (!extract_json_string(body, "path", fpath) ||
        !is_safe_abs_path(fpath) || is_protected_root(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Refused protected path\"}");
      return;
    }
    const bool ok = remove_recursive(fpath);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "POST" && path == "/api/fs/unzip") {
    std::string zpath, dest;
    if (!extract_json_string(body, "path", zpath) ||
        !extract_json_string(body, "dest", dest) ||
        !is_safe_abs_path(zpath) || !is_safe_abs_path(dest)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("unzip", true, {{zpath, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/zip") {
    std::string spath, dzip;
    if (!extract_json_string(body, "path", spath) ||
        !extract_json_string(body, "dest", dzip) ||
        !is_safe_abs_path(spath) || !is_safe_abs_path(dzip)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("zip", true, {{spath, dzip}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
    return;
  }
  if (method == "POST" && path == "/api/fs/backup_saves") {
    std::string dest_root, tid;
    if (!extract_json_string(body, "dest", dest_root) || !is_safe_abs_path(dest_root))
      dest_root = "/data/MaxHEN/backups/savedata";
    (void)extract_json_string(body, "tid", tid);
    if (!tid.empty() && !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    std::vector<FsTaskItem> items;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(hd)) != nullptr) {
        if (de->d_name[0] == '.')
          continue;
        const std::string ud = dest_root + "/" + de->d_name;
        if (tid.empty()) {
          for (const char *sub : {"savedata_prospero", "savedata_prospero_meta", "savedata", "savedata_meta"}) {
            const std::string sd = std::string("/user/home/") + de->d_name + "/" + sub;
            struct stat st {};
            if (::stat(sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
              mkdirs_for_parent(ud + "/x");
              (void)::mkdir(ud.c_str(), 0777);
              items.push_back({sd, ud + "/" + sub});
            }
          }
        } else {
          for (const char *sub : {"savedata_prospero", "savedata_prospero_meta", "savedata", "savedata_meta"}) {
            const std::string sd = std::string("/user/home/") + de->d_name + "/" + sub + "/" + tid;
            struct stat st {};
            if (::stat(sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
              mkdirs_for_parent(ud + "/" + sub + "/x");
              (void)::mkdir((ud + "/" + sub).c_str(), 0777);
              items.push_back({sd, ud + "/" + sub + "/" + tid});
            }
          }
        }
      }
      ::closedir(hd);
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No savedata found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/tools/plugin") {
    std::string pid_str, action;
    if (!extract_json_string(body, "id", pid_str) ||
        !extract_json_string(body, "action", action)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing id or action\"}");
      return;
    }
    const auto res = (action == "stop")
                         ? max::daemon::plugins::stop_plugin(pid_str)
                         : max::daemon::plugins::start_plugin(pid_str);
    send_json(fd, res.success ? 200 : 500,
              res.success ? "{\"ok\":true}"
                          : ("{\"ok\":false,\"message\":\"" + json_escape(res.error) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/tools/payload") {
    std::string ppath;
    if (!extract_json_string(body, "path", ppath) || !is_safe_abs_path(ppath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid payload path\"}");
      return;
    }
    const pid_t pid = elfldr_remote_max_launch_file_get_pid(ppath.c_str(), nullptr);
    send_json(fd, pid > 0 ? 200 : 500,
              pid > 0 ? ("{\"ok\":true,\"pid\":" + std::to_string(pid) + "}")
                      : "{\"ok\":false,\"message\":\"Failed to launch payload\"}");
    return;
  }
  if (method == "POST" && path == "/api/tools/kill_game") {
    const int pid = get_game_pid();
    if (pid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    force_kill_proc(pid);
    send_json(fd, 200, "{\"ok\":true,\"pid\":" + std::to_string(pid) + "}");
    return;
  }
  if (method == "POST" && path == "/api/tools/restart_shellui") {
    const int pid = get_shellui_pid();
    if (pid > 1)
      force_kill_proc(pid);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/cheats/toggle") {
    std::string sid, key;
    bool en = false;
    if (!extract_json_string(body, "session_id", sid) ||
        !extract_json_string(body, "cheat_key", key) ||
        !extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid cheat toggle\"}");
      return;
    }
    std::string st;
    const bool ok = IPC_Client::get_instance(true).toggle_game_cheat(sid, key, en, st);
    send_json(fd, ok ? 200 : 500,
              ok ? ("{\"ok\":true,\"message\":\"" + json_escape(st) + "\"}")
                 : ("{\"ok\":false,\"message\":\"" + json_escape(st) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/patches/toggle") {
    std::string tid, key;
    bool en = false;
    if (!extract_json_string(body, "tid", tid) ||
        !extract_json_string(body, "patch_key", key) ||
        !extract_json_bool(body, "enabled", en)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid patch toggle\"}");
      return;
    }
    int app_id = 0;
    std::string rtid;
    (void)get_running_app_tid(rtid, app_id);
    const int pid = get_game_pid();
    std::string st;
    const bool ok = IPC_Client::get_instance(true).set_game_patch(tid, key, en, st, pid, app_id);
    send_json(fd, ok ? 200 : 500,
              ok ? ("{\"ok\":true,\"message\":\"" + json_escape(st) + "\"}")
                 : ("{\"ok\":false,\"message\":\"" + json_escape(st) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/cheats/sync") {
    std::string out;
    const bool ok = IPC_Client::get_instance(true).download_cheats(nullptr, nullptr, out);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"message\":\"Cheat sync started\"}"
                 : "{\"ok\":false,\"message\":\"Cheat sync failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/profiles") {
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || tid.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing tid\"}");
      return;
    }
    bool en = true, ov = false, fps = false, hz120 = false, fan = false;
    int temp = 70;
    (void)extract_json_bool(body, "enabled", en);
    (void)extract_json_bool(body, "overlay_enabled", ov);
    (void)extract_json_bool(body, "overlay_fps", fps);
    (void)extract_json_bool(body, "force_120hz", hz120);
    (void)extract_json_bool(body, "enable_fan_speed", fan);
    (void)extract_json_int(body, "fan_threshold", temp);
    const bool ok = max::daemon::game_profiles::save_profile(
        tid, en, ov, fps, hz120, fan, temp);
    send_json(fd, ok ? 200 : 400,
              ok ? "{\"ok\":true,\"message\":\"Profile saved\"}"
                 : "{\"ok\":false,\"message\":\"Invalid title ID\"}");
    return;
  }
  if (method == "POST" && path == "/api/hero-theme") {
    std::string accent;
    if (!extract_json_string(body, "accent", accent) || accent.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing accent\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN", 0777);
    if (FILE *fp = std::fopen("/data/MaxHEN/hero_theme.cfg", "w")) {
      std::fprintf(fp, "accent=%s\n", accent.c_str());
      std::fclose(fp);
      send_json(fd, 200, "{\"ok\":true,\"accent\":\"" + json_escape(accent) + "\"}");
    } else {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to write hero_theme.cfg\"}");
    }
    return;
  }
  if (method == "POST" && path == "/api/tools/store_install") {
    std::string repo, asset;
    if (!extract_json_string(body, "repo", repo) ||
        !extract_json_string(body, "asset", asset) ||
        repo.empty() || asset.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing repo or asset\"}");
      return;
    }
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "repo", repo.c_str());
    cJSON_AddStringToObject(req, "asset", asset.c_str());
    char *printed = cJSON_PrintUnformatted(req);
    std::string io_buf = printed ? printed : "";
    cJSON_free(printed);
    cJSON_Delete(req);
    const bool ok = IPC_Client::get_instance(true).ipc_send_command(
        BREW_UTIL_INSTALL_PAYLOAD_URL, io_buf, "", 60000);
    send_json(fd, ok ? 200 : 500,
              ok && !io_buf.empty()
                  ? io_buf
                  : "{\"ok\":false,\"message\":\"Store install failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/patches/sync") {
    std::string out;
    const bool ok = IPC_Client::get_instance(true).ipc_send_command(
        BREW_UTIL_SYNC_PATCHES, out, "", 60000);
    send_json(fd, ok ? 200 : 500,
              ok && !out.empty() ? out
                                 : "{\"ok\":false,\"message\":\"Patch sync failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/games/dump") {
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    std::string src;
    const std::string cands[] = {
        "/mnt/sandbox/pfsmnt/" + tid + "-app0-patch0-union",
        "/mnt/sandbox/pfsmnt/" + tid + "-app0-nest",
        "/user/app/" + tid,
        "/mnt/ext0/user/app/" + tid,
    };
    struct stat st {};
    for (const auto &c : cands) {
      if (::stat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        src = c;
        break;
      }
    }
    if (src.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game path not found (launch game first for decrypted dump)\"}");
      return;
    }
    std::string dest_root = "/data/MaxHEN/dumps";
    if (::stat("/mnt/usb0", &st) == 0 && S_ISDIR(st.st_mode))
      dest_root = "/mnt/usb0/MaxHEN_dumps";
    (void)::mkdir(dest_root.c_str(), 0777);
    const std::string dest = dest_root + "/" + tid;
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", false, {{src, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"async\":true,\"dest\":\"" + json_escape(dest) +
                  "\",\"message\":\"Dumping " + json_escape(tid) + " in background\"}");
    return;
  }
  if (method == "POST" && path == "/api/games/launch") {
    std::string tid;
    if (!extract_json_string(body, "tid", tid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid Title ID\"}");
      return;
    }
    max::daemon::game_profiles::sync_save_vault_for_tid(tid, true);
    const int rc = launch_app_by_tid(tid.c_str());
    send_json(fd, rc >= 0 ? 200 : 500,
              rc >= 0 ? "{\"ok\":true,\"message\":\"Launched\"}"
                      : "{\"ok\":false,\"message\":\"Launch failed\"}");
    return;
  }
  if (method == "POST" && path == "/api/tools/sprx") {
    std::string id, action;
    bool val = true;
    if (!extract_json_string(body, "id", id) ||
        !extract_json_string(body, "action", action)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing id or action\"}");
      return;
    }
    (void)extract_json_bool(body, "value", val);
    max::sprx::SprxOperationResult res{};
    if (action == "enable")
      res = max::daemon::sprx_plugins::set_enabled(id, val);
    else if (action == "auto")
      res = max::daemon::sprx_plugins::set_auto_start(id, val);
    else
      res = max::daemon::sprx_plugins::load_now(id);
    send_json(fd, res.success ? 200 : 500,
              res.success ? "{\"ok\":true}"
                          : ("{\"ok\":false,\"message\":\"" + json_escape(res.error) + "\"}"));
    return;
  }
  if (method == "POST" && path == "/api/config/raw") {
    std::string content;
    if (!extract_json_string(body, "content", content)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing content\"}");
      return;
    }
    const bool ok = max::daemon::SaveDataStore::atomic_write_file(
        "/data/MaxHEN/config.ini", content.data(), content.size());
    if (ok)
      (void)load_settings(true);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }
  if (method == "GET" && path == "/api/saves/backups") {
    std::string json = "{\"ok\":true,\"backups\":[";
    bool first = true;
    struct BackupRoot { const char *root; const char *source; };
    const BackupRoot roots[] = {
      {"/mnt/usb0/MaxHEN/backups/savedata", "usb"},
      {"/mnt/usb0/ps5_savedata_backup", "usb"},
      {"/data/MaxHEN/backups/savedata", "local"},
    };
    for (const auto &br : roots) {
      DIR *ud = ::opendir(br.root);
      if (!ud) continue;
      struct dirent *ude = nullptr;
      while ((ude = ::readdir(ud)) != nullptr) {
        if (ude->d_name[0] == '.') continue;
        const std::string uid = ude->d_name;
        const std::string sd_dir = std::string(br.root) + "/" + uid + "/savedata";
        DIR *td = ::opendir(sd_dir.c_str());
        if (!td) continue;
        struct dirent *tde = nullptr;
        while ((tde = ::readdir(td)) != nullptr) {
          const std::string tid = tde->d_name;
          if (tid.size() != 9 || tid[0] == '.') continue;
          const std::string full = sd_dir + "/" + tid;
          struct stat st {};
          if (::stat(full.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
          const std::string meta_full = std::string(br.root) + "/" + uid + "/savedata_meta/" + tid;
          struct stat mst {};
          const bool has_meta = (::stat(meta_full.c_str(), &mst) == 0 && S_ISDIR(mst.st_mode));
          if (!first) json += ",";
          first = false;
          json += "{\"tid\":\"" + json_escape(tid) + "\",\"uid\":\"" + json_escape(uid) +
                  "\",\"source\":\"" + std::string(br.source) + "\",\"path\":\"" +
                  json_escape(full) + "\",\"meta_path\":\"" +
                  (has_meta ? json_escape(meta_full) : "") + "\",\"mtime\":" +
                  std::to_string(static_cast<long long>(st.st_mtime)) + "}";
        }
        ::closedir(td);
      }
      ::closedir(ud);
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/saves/restore") {
    std::string uid, tid, src_path, meta_path;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !extract_json_string(body, "path", src_path) ||
        !is_safe_segment(uid) || !is_valid_tid(tid) || !is_safe_abs_path(src_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid save restore parameters\"}");
      return;
    }
    (void)extract_json_string(body, "meta_path", meta_path);
    const std::string dst_sd = "/user/home/" + uid + "/savedata/" + tid;
    const std::string dst_md = "/user/home/" + uid + "/savedata_meta/" + tid;
    struct stat st {};
    if (::stat(dst_sd.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      const std::string snap = "/data/MaxHEN/backups/savedata/.pre_restore/" + uid + "/savedata/" + tid;
      mkdirs_for_parent(snap);
      (void)copy_recursive(dst_sd, snap, true, false);
    }
    mkdirs_for_parent(dst_sd);
    std::vector<FsTaskItem> items;
    items.push_back({src_path, dst_sd});
    if (!meta_path.empty() && is_safe_abs_path(meta_path)) {
      mkdirs_for_parent(dst_md);
      items.push_back({meta_path, dst_md});
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "GET" && path == "/api/ps4mount/games") {
    int st_code = 200;
    std::string resp;
    if (!proxy_local_http(8770, "GET", "/api/games", "", st_code, resp)) {
      send_json(fd, 200, "{\"ok\":false,\"offline\":true,\"message\":\"ps4mount not running on :8770\"}");
      return;
    }
    send_json(fd, st_code, resp);
    return;
  }
  if (method == "POST" && path == "/api/ps4mount/action") {
    std::string endpoint;
    if (!extract_json_string(body, "endpoint", endpoint) ||
        (endpoint.rfind("/api/mount", 0) != 0 &&
         endpoint.rfind("/api/unmount", 0) != 0 &&
         endpoint.rfind("/api/rescan", 0) != 0 &&
         endpoint.rfind("/api/launch", 0) != 0 &&
         endpoint.rfind("/api/exclude", 0) != 0 &&
         endpoint.rfind("/api/include", 0) != 0)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid ps4mount endpoint\"}");
      return;
    }
    int st_code = 200;
    std::string resp;
    if (!proxy_local_http(8770, "POST", endpoint, "", st_code, resp)) {
      send_json(fd, 502, "{\"ok\":false,\"offline\":true,\"message\":\"ps4mount not reachable\"}");
      return;
    }
    if (endpoint.rfind("/api/unmount", 0) == 0) {
      (void)max::daemon::game_profiles::sync_all_save_vault();
    } else if (endpoint.rfind("/api/mount", 0) == 0 ||
               endpoint.rfind("/api/launch", 0) == 0) {
      const size_t q = endpoint.find("tid=");
      if (q != std::string::npos && q + 13 <= endpoint.size())
        max::daemon::game_profiles::sync_save_vault_for_tid(endpoint.substr(q + 4, 9), true);
    }
    send_json(fd, st_code, resp.empty() ? "{\"ok\":true}" : resp);
    return;
  }
  if (method == "POST" && path == "/api/system/backup_db") {
    std::string dest_root;
    if (!extract_json_string(body, "dest", dest_root) || !is_safe_abs_path(dest_root))
      dest_root = "/data/MaxHEN/backups/db";
    std::vector<FsTaskItem> items;
    const char *dbs[] = {"/system_data/priv/mms/app.db", "/system_data/priv/mms/addcont.db"};
    for (const char *dbp : dbs) {
      struct stat st {};
      if (::stat(dbp, &st) == 0 && S_ISREG(st.st_mode)) {
        const char *bn = std::strrchr(dbp, '/');
        const std::string dst = dest_root + "/" + (bn ? bn + 1 : "db.bin");
        mkdirs_for_parent(dst);
        items.push_back({dbp, dst});
      }
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No system DB files found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/system/diag_zip") {
    handle_system_diag_zip(fd);
    return;
  }
  if (method == "POST" && path == "/api/cheats/import_url") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// LAN URLs are supported\"}");
      return;
    }
    const size_t sl = url.find_last_of('/');
    std::string fname = (sl == std::string::npos) ? "cheat_pack.zip" : url.substr(sl + 1);
    const size_t qm = fname.find('?');
    if (qm != std::string::npos) fname.resize(qm);
    if (fname.empty() || !is_safe_segment(fname)) fname = "cheat_pack.zip";
    const bool is_zip = (fname.size() > 4 && fname.substr(fname.size() - 4) == ".zip");
    (void)::mkdir("/data/MaxHEN/cheats", 0777);
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string dl_path = is_zip ? "/data/MaxHEN/tmp/cheat_pack.zip" : ("/data/MaxHEN/cheats/" + fname);
    std::string err;
    if (!download_http_pkg(url, dl_path, err, false)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    if (is_zip) {
      int cnt = 0;
      const bool uok = unzip_archive(dl_path, "/data/MaxHEN/cheats", cnt, err, false);
      (void)::unlink(dl_path.c_str());
      if (!uok) {
        send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
        return;
      }
      send_json(fd, 200, "{\"ok\":true,\"extracted\":" + std::to_string(cnt) + "}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"saved\":\"" + json_escape(dl_path) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/cheats/import_file") {
    std::string src_path;
    if (!extract_json_string(body, "path", src_path) || !is_safe_abs_path(src_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN/cheats", 0777);
    const bool is_zip = (src_path.size() > 4 && src_path.substr(src_path.size() - 4) == ".zip");
    std::string err;
    if (is_zip) {
      int cnt = 0;
      if (!unzip_archive(src_path, "/data/MaxHEN/cheats", cnt, err, false)) {
        send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
        return;
      }
      send_json(fd, 200, "{\"ok\":true,\"extracted\":" + std::to_string(cnt) + "}");
      return;
    }
    const size_t sl = src_path.find_last_of('/');
    const std::string fname = (sl == std::string::npos) ? "cheat.json" : src_path.substr(sl + 1);
    if (!is_safe_segment(fname)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid filename\"}");
      return;
    }
    const std::string dst = "/data/MaxHEN/cheats/" + fname;
    if (!copy_recursive(src_path, dst, true, false)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to copy cheat file\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"saved\":\"" + json_escape(dst) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/restore_db") {
    std::string src_dir;
    if (!extract_json_string(body, "src", src_dir) || !is_safe_abs_path(src_dir))
      src_dir = "/data/MaxHEN/backups/db";
    std::vector<FsTaskItem> items;
    const char *dbs[] = {"app.db", "addcont.db"};
    for (const char *name : dbs) {
      const std::string sp = src_dir + "/" + name;
      struct stat st {};
      if (::stat(sp.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        items.push_back({sp, std::string("/system_data/priv/mms/") + name});
      }
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No DB backup found in " + json_escape(src_dir) + "\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "POST" && path == "/api/system/clean_tmp") {
    uint64_t freed = 0;
    const char *dirs[] = {"/data/MaxHEN/tmp"};
    for (const char *dpath : dirs) {
      DIR *d = ::opendir(dpath);
      if (!d) continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
          continue;
        const std::string fp = std::string(dpath) + "/" + de->d_name;
        struct stat st {};
        if (::lstat(fp.c_str(), &st) == 0) {
          freed += static_cast<uint64_t>(st.st_size);
          (void)remove_recursive(fp, false);
        }
      }
      ::closedir(d);
    }
    send_json(fd, 200, "{\"ok\":true,\"freed\":" + std::to_string(freed) + "}");
    return;
  }
  if (method == "POST" && path == "/api/tools/notify") {
    std::string msg;
    if (!extract_json_string(body, "message", msg) || msg.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing message\"}");
      return;
    }
    max_notify(true, "%s", msg.c_str());
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }
  if (method == "GET" && path == "/api/media/list") {
    struct MediaItem {
      std::string name;
      std::string path;
      std::string type;
      uint64_t size = 0;
      long long mtime = 0;
    };
    std::vector<MediaItem> list;
    auto scan_media = [&](auto &self, const std::string &dir_path, const char *kind, int depth) -> void {
      if (depth > 4 || list.size() >= 300) return;
      DIR *d = ::opendir(dir_path.c_str());
      if (!d) return;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr && list.size() < 300) {
        if (de->d_name[0] == '.') continue;
        const std::string full = dir_path + "/" + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
          self(self, full, kind, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
          const std::string nm = de->d_name;
          const size_t dot = nm.find_last_of('.');
          if (dot == std::string::npos) continue;
          std::string ext = nm.substr(dot);
          for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
          const bool ok_ext = (std::strcmp(kind, "photo") == 0)
              ? (ext == ".jpg" || ext == ".jpeg" || ext == ".png")
              : (ext == ".mp4" || ext == ".webm");
          if (ok_ext) {
            list.push_back({nm, full, kind, static_cast<uint64_t>(st.st_size),
                            static_cast<long long>(st.st_mtime)});
          }
        }
      }
      ::closedir(d);
    };
    scan_media(scan_media, "/user/av_contents/photo", "photo", 0);
    scan_media(scan_media, "/user/av_contents/video", "video", 0);
    std::sort(list.begin(), list.end(), [](const MediaItem &a, const MediaItem &b) {
      return a.mtime > b.mtime;
    });
    std::string json = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < list.size(); ++i) {
      if (i > 0) json += ",";
      json += "{\"name\":\"" + json_escape(list[i].name) + "\",\"path\":\"" +
              json_escape(list[i].path) + "\",\"type\":\"" + list[i].type +
              "\",\"size\":" + std::to_string(list[i].size) +
              ",\"mtime\":" + std::to_string(list[i].mtime) + "}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/media/zip") {
    cJSON *root = cJSON_Parse(body.c_str());
    const cJSON *paths = root ? cJSON_GetObjectItemCaseSensitive(root, "paths") : nullptr;
    if (!paths || !cJSON_IsArray(paths) || cJSON_GetArraySize(paths) <= 0) {
      if (root) cJSON_Delete(root);
      send_json(fd, 400, "{\"ok\":false,\"message\":\"No media paths selected\"}");
      return;
    }
    static std::atomic<uint64_t> g_mzip_seq{0};
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string zpath = "/data/MaxHEN/tmp/media_" +
                              std::to_string(g_mzip_seq.fetch_add(1, std::memory_order_relaxed)) + ".zip";
    mz_zip_archive za{};
    if (!mz_zip_writer_init_file(&za, zpath.c_str(), 0)) {
      cJSON_Delete(root);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot create zip\"}");
      return;
    }
    int added = 0;
    const int n = cJSON_GetArraySize(paths);
    for (int i = 0; i < n; ++i) {
      const cJSON *it = cJSON_GetArrayItem(paths, i);
      if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
      const std::string fp = it->valuestring;
      if (!is_safe_abs_path(fp)) continue;
      const size_t sl = fp.find_last_of('/');
      const std::string bn = (sl == std::string::npos) ? fp : fp.substr(sl + 1);
      if (mz_zip_writer_add_file(&za, bn.c_str(), fp.c_str(), nullptr, 0, MZ_NO_COMPRESSION))
        ++added;
    }
    const bool ok = added > 0 && mz_zip_writer_finalize_archive(&za);
    mz_zip_writer_end(&za);
    cJSON_Delete(root);
    if (!ok) {
      (void)::unlink(zpath.c_str());
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to pack media zip\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(zpath) + "\",\"count\":" + std::to_string(added) + "}");
    return;
  }
  if (method == "GET" && path == "/api/fs/hex") {
    const std::string fpath = query_param(query, "path");
    const std::string off_s = query_param(query, "offset");
    if (!is_safe_abs_path(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    struct stat st {};
    if (::stat(fpath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"File not found\"}");
      return;
    }
    const uint64_t fsz = static_cast<uint64_t>(st.st_size);
    const uint64_t off = off_s.empty() ? 0ULL : std::strtoull(off_s.c_str(), nullptr, 10);
    const size_t want = (off < fsz) ? static_cast<size_t>(std::min<uint64_t>(4096ULL, fsz - off)) : 0u;
    std::vector<uint8_t> buf(want);
    if (want > 0) {
      const int in_fd = ::open(fpath.c_str(), O_RDONLY);
      if (in_fd < 0 || !read_at(in_fd, off, buf.data(), want)) {
        if (in_fd >= 0) ::close(in_fd);
        send_json(fd, 500, "{\"ok\":false,\"message\":\"Read failed\"}");
        return;
      }
      ::close(in_fd);
    }
    static const char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(want * 2);
    for (uint8_t b : buf) {
      hex.push_back(kHex[b >> 4]);
      hex.push_back(kHex[b & 0xF]);
    }
    send_json(fd, 200,
              "{\"ok\":true,\"size\":" + std::to_string(fsz) +
                  ",\"offset\":" + std::to_string(off) +
                  ",\"hex\":\"" + hex + "\"}");
    return;
  }
  if (method == "GET" && path == "/api/trophies/list") {
    std::string json = "{\"ok\":true,\"trophies\":[";
    bool first = true;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *hde = nullptr;
      while ((hde = ::readdir(hd)) != nullptr) {
        if (hde->d_name[0] == '.') continue;
        const std::string uid = hde->d_name;
        const char *sub_names[] = {"trophy2", "trophy"};
        for (const char *sn : sub_names) {
          const std::string base = "/user/home/" + uid + "/" + sn;
          DIR *td = ::opendir(base.c_str());
          if (!td) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(td)) != nullptr) {
            if (tde->d_name[0] == '.') continue;
            const std::string nm = tde->d_name;
            const std::string full = base + "/" + nm;
            struct stat st {};
            if (::stat(full.c_str(), &st) != 0) continue;
            if (!first) json += ",";
            first = false;
            json += "{\"uid\":\"" + json_escape(uid) + "\",\"kind\":\"" +
                    std::string(sn) + "\",\"name\":\"" + json_escape(nm) +
                    "\",\"path\":\"" + json_escape(full) + "\"}";
          }
          ::closedir(td);
        }
      }
      ::closedir(hd);
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/trophies/backup") {
    std::string dest_root;
    if (!extract_json_string(body, "dest", dest_root) || !is_safe_abs_path(dest_root))
      dest_root = "/data/MaxHEN/backups/trophies";
    std::vector<FsTaskItem> items;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(hd)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const char *sub_names[] = {"trophy2", "trophy"};
        for (const char *sn : sub_names) {
          const std::string src = std::string("/user/home/") + de->d_name + "/" + sn;
          struct stat st {};
          if (::stat(src.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            const std::string dst = dest_root + "/" + de->d_name + "/" + sn;
            mkdirs_for_parent(dst);
            items.push_back({src, dst});
          }
        }
      }
      ::closedir(hd);
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No trophy directories found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  }
  if (method == "POST" && path == "/api/system/shutdown_stack") {
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Stopping MaxHEN stack...\"}");
    daemon_request_stack_shutdown();
    return;
  }
  if (method == "POST" && path == "/api/system/emergency_poweroff") {
    const int saved = max::daemon::game_profiles::sync_all_save_vault();
    const int usb = max::daemon::game_profiles::mirror_vault_to_usb();
    ::sync();
    send_json(fd, 200,
              "{\"ok\":true,\"message\":\"Saves backed up (" +
                  std::to_string(saved) + (usb >= 0 ? " + USB0" : "") +
                  "), SSD synced. Powering off cleanly...\"}");
    std::thread([]() {
      ::usleep(300000);
      perform_clean_poweroff();
    }).detach();
    return;
  }
  if (method == "POST" && path == "/api/system/emergency_reboot") {
    const int saved = max::daemon::game_profiles::sync_all_save_vault();
    const int usb = max::daemon::game_profiles::mirror_vault_to_usb();
    ::sync();
    send_json(fd, 200,
              "{\"ok\":true,\"message\":\"Saves backed up (" +
                  std::to_string(saved) + (usb >= 0 ? " + USB0" : "") +
                  "), SSD synced. Rebooting...\"}");
    std::thread([]() {
      ::usleep(300000);
      ::sync();
      using RebootFn = int (*)();
      RebootFn fn = reinterpret_cast<RebootFn>(::dlsym(RTLD_DEFAULT, "sceKernelReboot"));
      if (fn) {
        (void)fn();
      }
      (void)::syscall(55, 0);
    }).detach();
    return;
  }
  if (method == "GET" && path == "/api/stats.json") {
    handle_info(fd);
    return;
  }
  if (method == "GET" && path == "/metrics") {
    int cpu_t = 0, soc_t = 0;
    (void)sceKernelGetCpuTemperature(&cpu_t);
    (void)sceKernelGetSocSensorTemperature(0, &soc_t);
    std::string gtid;
    int gappid = 0;
    const bool has_game = get_running_app_tid(gtid, gappid);
    MaxFpsSample fps_s{};
    const int fps_v = (max_fps_read(&fps_s) == 0 && fps_s.valid != 0)
                          ? static_cast<int>(fps_s.fps + 0.5f)
                          : 0;
    struct statvfs sv_d {}, sv_u {};
    const uint64_t df = (::statvfs("/data", &sv_d) == 0) ? static_cast<uint64_t>(sv_d.f_bavail) * sv_d.f_frsize : 0;
    const uint64_t uf = (::statvfs("/user", &sv_u) == 0) ? static_cast<uint64_t>(sv_u.f_bavail) * sv_u.f_frsize : 0;
    const long long up = g_start_time > 0 ? static_cast<long long>(std::time(nullptr) - g_start_time) : 0LL;
    std::string out =
        "# TYPE maxhen_cpu_temp_celsius gauge\nmaxhen_cpu_temp_celsius " + std::to_string(cpu_t) + "\n"
        "# TYPE maxhen_soc_temp_celsius gauge\nmaxhen_soc_temp_celsius " + std::to_string(soc_t) + "\n"
        "# TYPE maxhen_fps gauge\nmaxhen_fps " + std::to_string(fps_v) + "\n"
        "# TYPE maxhen_game_running gauge\nmaxhen_game_running " + std::string(has_game ? "1" : "0") + "\n"
        "# TYPE maxhen_data_free_bytes gauge\nmaxhen_data_free_bytes " + std::to_string(df) + "\n"
        "# TYPE maxhen_user_free_bytes gauge\nmaxhen_user_free_bytes " + std::to_string(uf) + "\n"
        "# TYPE maxhen_uptime_seconds counter\nmaxhen_uptime_seconds " + std::to_string(up) + "\n"
        "# TYPE maxhen_ps4mount_active gauge\nmaxhen_ps4mount_active " + std::string(is_port_open_local(8770) ? "1" : "0") + "\n";
    send_response(fd, 200, "OK", "text/plain; version=0.0.4; charset=utf-8", out.data(), out.size());
    return;
  }
  if (method == "GET" && path == "/api/system/speedtest_dl") {
    const std::string mb_s = query_param(query, "mb");
    uint64_t mb = mb_s.empty() ? 16ULL : std::strtoull(mb_s.c_str(), nullptr, 10);
    if (mb < 1ULL) mb = 1ULL;
    if (mb > 64ULL) mb = 64ULL;
    const uint64_t total = mb * 1024ULL * 1024ULL;
    char hdr[256];
    const int hn = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
        "Content-Length: %llu\r\nCache-Control: no-store\r\n"
        "Connection: close\r\nAccess-Control-Allow-Origin: *\r\n\r\n",
        static_cast<unsigned long long>(total));
    if (hn > 0 && !write_all_fd(fd, hdr, static_cast<size_t>(hn)))
      return;
    std::vector<char> buf(kIoBufBytes, 'O');
    uint64_t rem = total;
    while (rem > 0) {
      const size_t chunk = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
      size_t off = 0;
      while (off < chunk) {
        const ssize_t w = send(fd, buf.data() + off, chunk - off, 0);
        if (w <= 0) return;
        off += static_cast<size_t>(w);
      }
      rem -= chunk;
    }
    return;
  }
  if (method == "GET" && path == "/api/system/mounts") {
    const char *cands[] = {"/", "/data", "/user", "/system", "/system_ex",
                           "/mnt/usb0", "/mnt/usb1", "/mnt/ext0", "/mnt/ext1"};
    struct stat st_mnt {};
    const bool has_mnt = (::stat("/mnt", &st_mnt) == 0);
    std::string json = "{\"ok\":true,\"mounts\":[";
    bool first = true;
    for (const char *mp : cands) {
      struct stat st {};
      if (::stat(mp, &st) != 0 || !S_ISDIR(st.st_mode))
        continue;
      if (std::strncmp(mp, "/mnt/", 5) == 0 && has_mnt && st.st_dev == st_mnt.st_dev)
        continue;
      struct statvfs sv {};
      if (::statvfs(mp, &sv) != 0 || sv.f_blocks == 0)
        continue;
      const uint64_t tot = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
      const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
      if (!first) json += ",";
      first = false;
      json += "{\"path\":\"" + std::string(mp) + "\",\"total\":" +
              std::to_string(tot) + ",\"free\":" + std::to_string(avail) + "}";
    }
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "GET" && path == "/api/fs/search") {
    const std::string root = query_param(query, "root");
    const std::string q_raw = query_param(query, "q");
    const std::string min_mb_s = query_param(query, "min_mb");
    if (!is_safe_abs_path(root)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid root\"}");
      return;
    }
    std::string q = q_raw;
    for (char &c : q) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const uint64_t min_bytes = min_mb_s.empty() ? 0ULL : std::strtoull(min_mb_s.c_str(), nullptr, 10) * 1024ULL * 1024ULL;
    std::string json = "{\"ok\":true,\"items\":[";
    bool first = true;
    size_t count = 0;
    auto walk = [&](auto &self, const std::string &dir_p, int depth) -> void {
      if (depth > 6 || count >= 150) return;
      DIR *d = ::opendir(dir_p.c_str());
      if (!d) return;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr && count < 150) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
          continue;
        const std::string full = (dir_p == "/" ? "/" : dir_p + "/") + de->d_name;
        if (full == "/dev" || full == "/proc") continue;
        struct stat st {};
        if (::lstat(full.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) continue;
        const bool is_dir = S_ISDIR(st.st_mode);
        const uint64_t sz = is_dir ? 0ULL : static_cast<uint64_t>(st.st_size);
        std::string nm_l = de->d_name;
        for (char &c : nm_l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool match_q = q.empty() || (nm_l.find(q) != std::string::npos);
        const bool match_sz = (min_bytes == 0ULL) || (!is_dir && sz >= min_bytes);
        if (match_q && match_sz && (!q.empty() || min_bytes > 0ULL)) {
          if (!first) json += ",";
          first = false;
          ++count;
          json += "{\"name\":\"" + json_escape(de->d_name) + "\",\"path\":\"" +
                  json_escape(full) + "\",\"size\":" + std::to_string(sz) +
                  ",\"dir\":" + (is_dir ? "true" : "false") + "}";
        }
        if (is_dir) self(self, full, depth + 1);
      }
      ::closedir(d);
    };
    walk(walk, root, 0);
    json += "]}";
    send_json(fd, 200, json);
    return;
  }
  if (method == "POST" && path == "/api/store/fetch") {
    std::string url;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// LAN feed URLs are supported\"}");
      return;
    }
    static std::atomic<uint64_t> g_feed_seq{0};
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string tmp_p = "/data/MaxHEN/tmp/feed_" +
                              std::to_string(g_feed_seq.fetch_add(1, std::memory_order_relaxed)) + ".json";
    std::string err;
    if (!download_http_pkg(url, tmp_p, err, false)) {
      (void)::unlink(tmp_p.c_str());
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    struct stat st {};
    std::string raw;
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 2 * 1024 * 1024) {
      const int ffd = ::open(tmp_p.c_str(), O_RDONLY);
      if (ffd >= 0) {
        raw.resize(static_cast<size_t>(st.st_size));
        if (!raw.empty() && !read_at(ffd, 0, raw.data(), raw.size()))
          raw.clear();
        ::close(ffd);
      }
    }
    (void)::unlink(tmp_p.c_str());
    if (raw.empty()) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Feed empty or too large\"}");
      return;
    }
    send_json(fd, 200, raw);
    return;
  }

  if (method == "POST" && path == "/api/mem/aob") {
    std::string pat;
    bool exec_only = true;
    if (!extract_json_string(body, "pattern", pat) || pat.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing AOB pattern\"}");
      return;
    }
    (void)extract_json_bool(body, "exec_only", exec_only);
    std::string tid;
    int appid = 0;
    const int gpid = get_running_app_tid(tid, appid) ? get_game_pid() : -1;
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game\"}");
      return;
    }
    std::vector<max::daemon::mem_scan::ScanHit> hits;
    size_t total = 0;
    uint64_t base = 0;
    std::string err;
    if (!max::daemon::mem_scan::aob_scan(gpid, pat, exec_only, hits, total, base, err)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"total\":" + std::to_string(total) + ",\"hits\":[";
    for (size_t i = 0; i < hits.size(); ++i) {
      if (i > 0) j += ",";
      char abuf[32]{}, obuf[32]{};
      std::snprintf(abuf, sizeof(abuf), "0x%llx", static_cast<unsigned long long>(hits[i].addr));
      std::snprintf(obuf, sizeof(obuf), "0x%llx", static_cast<unsigned long long>(hits[i].offset));
      j += "{\"addr\":\"" + std::string(abuf) + "\",\"offset\":\"" +
           std::string(obuf) + "\",\"value\":\"" + json_escape(hits[i].value) + "\"}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/cheats/auto_adopt") {
    std::string cpath, tid;
    if (!extract_json_string(body, "path", cpath) || !is_safe_abs_path(cpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid cheat file path\"}");
      return;
    }
    int appid = 0;
    if (!extract_json_string(body, "title_id", tid) || tid.size() != 9) {
      if (!get_running_app_tid(tid, appid)) {
        send_json(fd, 404, "{\"ok\":false,\"message\":\"No running game to adopt for\"}");
        return;
      }
    }
    const int gpid = get_game_pid();
    if (gpid <= 1) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Game PID unavailable\"}");
      return;
    }
    std::string out_path, err;
    size_t reloc = 0, total_mods = 0;
    if (!max::daemon::mem_scan::adopt_cheat_json(gpid, tid, cpath, out_path,
                                                 reloc, total_mods, err)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200,
              "{\"ok\":true,\"path\":\"" + json_escape(out_path) +
                  "\",\"relocated\":" + std::to_string(reloc) +
                  ",\"total\":" + std::to_string(total_mods) + "}");
    return;
  }

  if (method == "GET" && path == "/api/dlqueue/list") {
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    std::string j = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < g_dlq.size(); ++i) {
      if (i > 0) j += ",";
      const auto &it = g_dlq[i];
      uint64_t cur_sz = 0;
      struct stat st {};
      if (::stat(it.dest.c_str(), &st) == 0 && st.st_size > 0)
        cur_sz = static_cast<uint64_t>(st.st_size);
      j += "{\"id\":" + std::to_string(it.id) +
           ",\"name\":\"" + json_escape(it.name) +
           "\",\"url\":\"" + json_escape(it.url) +
           "\",\"status\":\"" + json_escape(it.status) +
           "\",\"error\":\"" + json_escape(it.error) +
           "\",\"bytes\":" + std::to_string(cur_sz) +
           ",\"auto_install\":" + (it.auto_install ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/dlqueue/add") {
    std::string urls_txt;
    if (!extract_json_string(body, "urls", urls_txt) || urls_txt.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing urls\"}");
      return;
    }
    bool auto_install = true;
    bool delete_after = false;
    (void)extract_json_bool(body, "auto_install", auto_install);
    (void)extract_json_bool(body, "delete_after", delete_after);

    int added = 0;
    {
      std::lock_guard<std::mutex> lock(g_dlq_mu);
      size_t p = 0;
      while (p < urls_txt.size()) {
        size_t e = urls_txt.find('\n', p);
        if (e == std::string::npos) e = urls_txt.size();
        std::string u = urls_txt.substr(p, e - p);
        while (!u.empty() && (u.back() == '\r' || u.back() == ' ' || u.back() == '\t'))
          u.pop_back();
        size_t s = 0;
        while (s < u.size() && (u[s] == ' ' || u[s] == '\t')) ++s;
        if (s > 0) u = u.substr(s);
        if (u.rfind("http://", 0) == 0) {
          const size_t sl = u.find_last_of('/');
          const std::string nm = sanitize_pkg_name(
              sl == std::string::npos ? "remote.pkg" : u.substr(sl + 1));
          DlQueueItem it{};
          it.id = g_dlq_next_id++;
          it.url = u;
          it.name = nm;
          it.dest = std::string(kPkgStageDir) + "/" + nm;
          it.auto_install = auto_install;
          it.delete_after = delete_after;
          g_dlq.push_back(std::move(it));
          ++added;
        }
        p = e + 1;
      }
      if (added > 0)
        ensure_dlq_worker_locked();
    }
    if (added == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"No valid http:// URLs found\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"added\":" + std::to_string(added) + "}");
    return;
  }

  if (method == "POST" && path == "/api/dlqueue/remove") {
    std::string id_s;
    if (!extract_json_string(body, "id", id_s)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing id\"}");
      return;
    }
    const uint64_t tid_n = std::strtoull(id_s.c_str(), nullptr, 10);
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    for (auto it = g_dlq.begin(); it != g_dlq.end(); ++it) {
      if (it->id == tid_n) {
        if (it->status == "downloading") {
          it->cancelled = true;
        } else {
          g_dlq.erase(it);
        }
        break;
      }
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "POST" && path == "/api/dlqueue/clear") {
    std::lock_guard<std::mutex> lock(g_dlq_mu);
    g_dlq.erase(std::remove_if(g_dlq.begin(), g_dlq.end(),
                               [](const DlQueueItem &it) {
                                 return it.status == "done" ||
                                        it.status == "error" ||
                                        it.status == "cancelled";
                               }),
                g_dlq.end());
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "GET" && path == "/api/klog/crashes") {
    std::string j = "{\"ok\":true,\"crashes\":[";
    bool first = true;
    DIR *d = ::opendir("/data/MaxHEN/crashes");
    if (d) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const std::string full = std::string("/data/MaxHEN/crashes/") + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!first) j += ",";
        first = false;
        j += "{\"name\":\"" + json_escape(de->d_name) + "\",\"path\":\"" +
             json_escape(full) + "\",\"size\":" + std::to_string(st.st_size) +
             ",\"mtime\":" + std::to_string(st.st_mtime) + "}";
      }
      ::closedir(d);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/klog/snapshot") {
    const std::string p = max::daemon::klog::capture_crash_snapshot("manual snapshot");
    if (p.empty()) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to write crash snapshot\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"path\":\"" + json_escape(p) + "\"}");
    return;
  }

  if (method == "POST" && path == "/api/trophies/restore") {
    std::string src_root;
    if (!extract_json_string(body, "src", src_root) || !is_safe_abs_path(src_root))
      src_root = "/data/MaxHEN/backups/trophies";
    std::vector<FsTaskItem> items;
    DIR *hd = ::opendir(src_root.c_str());
    if (hd) {
      struct dirent *de = nullptr;
      while ((de = ::readdir(hd)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const char *sub_names[] = {"trophy2", "trophy"};
        for (const char *sn : sub_names) {
          const std::string src = src_root + "/" + de->d_name + "/" + sn;
          struct stat st {};
          if (::stat(src.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            const std::string dst = std::string("/user/home/") + de->d_name + "/" + sn;
            mkdirs_for_parent(dst);
            items.push_back({src, dst});
          }
        }
      }
      ::closedir(hd);
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No backed-up trophies found\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("copy", true, std::move(items), true, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Restoring trophies in background\"}");
    return;
  }

  if (method == "POST" && path == "/api/trophies/delete") {
    std::string tpath;
    if (!extract_json_string(body, "path", tpath) || !is_safe_abs_path(tpath) ||
        tpath.rfind("/user/home/", 0) != 0 ||
        (tpath.find("/trophy2/") == std::string::npos &&
         tpath.find("/trophy/") == std::string::npos)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid trophy path\"}");
      return;
    }
    if (!remove_recursive(tpath)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to remove trophy folder\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  }

  if (method == "GET" && path == "/api/storage/analyze") {
    std::string j = "{\"ok\":true,\"mounts\":[";
    const char *mpaths[] = {"/data", "/user", "/mnt/usb0", "/mnt/usb1"};
    bool first_m = true;
    for (const char *mp : mpaths) {
      struct statvfs sv {};
      if (::statvfs(mp, &sv) != 0 || sv.f_blocks == 0) continue;
      if (!first_m) j += ",";
      first_m = false;
      const uint64_t total_mb =
          (static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize) / (1024ULL * 1024ULL);
      const uint64_t free_mb =
          (static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize) / (1024ULL * 1024ULL);
      j += "{\"path\":\"" + std::string(mp) + "\",\"total_mb\":" +
           std::to_string(total_mb) + ",\"free_mb\":" + std::to_string(free_mb) + "}";
    }
    j += "],\"orphans\":[";
    bool first_o = true;
    const char *scan_dirs[] = {"/data/pkg", "/user/download", "/data/MaxHEN/tmp", "/data/MaxHEN/crashes"};
    for (const char *sd : scan_dirs) {
      DIR *d = ::opendir(sd);
      if (!d) continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const std::string full = std::string(sd) + "/" + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!first_o) j += ",";
        first_o = false;
        j += "{\"name\":\"" + json_escape(de->d_name) + "\",\"path\":\"" +
             json_escape(full) + "\",\"size_mb\":" +
             std::to_string(static_cast<uint64_t>(st.st_size) / (1024ULL * 1024ULL)) +
             ",\"size\":" + std::to_string(st.st_size) + "}";
      }
      ::closedir(d);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/storage/clean_orphans") {
    uint64_t freed = 0;
    int removed = 0;
    const char *clean_dirs[] = {"/data/MaxHEN/tmp", "/data/MaxHEN/crashes"};
    for (const char *cd : clean_dirs) {
      DIR *d = ::opendir(cd);
      if (!d) continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        const std::string full = std::string(cd) + "/" + de->d_name;
        struct stat st {};
        if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
          if (::unlink(full.c_str()) == 0) {
            freed += static_cast<uint64_t>(st.st_size);
            ++removed;
          }
        }
      }
      ::closedir(d);
    }
    send_json(fd, 200,
              "{\"ok\":true,\"removed\":" + std::to_string(removed) +
                  ",\"freed_mb\":" + std::to_string(freed / (1024ULL * 1024ULL)) + "}");
    return;
  }

  if (method == "POST" && path == "/api/storage/bench") {
    std::string target_dir = "/data/MaxHEN";
    (void)extract_json_string(body, "dir", target_dir);
    if (!is_safe_abs_path(target_dir))
      target_dir = "/data/MaxHEN";
    const std::string bfile = target_dir + "/.maxhen_bench.tmp";
    constexpr size_t kBenchBytes = 16u * 1024u * 1024u;
    std::vector<char> blk(256u * 1024u, 0x5A);
    struct timespec t0 {}, t1 {}, t2 {};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int wfd = ::open(bfile.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (wfd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Cannot write benchmark file\"}");
      return;
    }
    size_t left = kBenchBytes;
    bool wok = true;
    while (left > 0) {
      const size_t n = std::min(left, blk.size());
      if (!write_all_fd(wfd, blk.data(), n)) { wok = false; break; }
      left -= n;
    }
    (void)::fsync(wfd);
    ::close(wfd);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (!wok) {
      (void)::unlink(bfile.c_str());
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Disk write failed\"}");
      return;
    }
    const int rfd = ::open(bfile.c_str(), O_RDONLY);
    if (rfd >= 0) {
      while (::read(rfd, blk.data(), blk.size()) > 0) {}
      ::close(rfd);
    }
    clock_gettime(CLOCK_MONOTONIC, &t2);
    (void)::unlink(bfile.c_str());
    const double wsec = std::max(0.001, (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9);
    const double rsec = std::max(0.001, (t2.tv_sec - t1.tv_sec) + (t2.tv_nsec - t1.tv_nsec) / 1e9);
    const double w_mbps = (static_cast<double>(kBenchBytes) / (1024.0 * 1024.0)) / wsec;
    const double r_mbps = (static_cast<double>(kBenchBytes) / (1024.0 * 1024.0)) / rsec;
    char out[160]{};
    std::snprintf(out, sizeof(out),
                  "{\"ok\":true,\"write_mbps\":%.1f,\"read_mbps\":%.1f}",
                  w_mbps, r_mbps);
    send_json(fd, 200, out);
    return;
  }

  if (method == "GET" && path == "/api/saves/live") {
    std::string j = "{\"ok\":true,\"saves\":[";
    bool first = true;
    DIR *hd = ::opendir("/user/home");
    if (hd) {
      struct dirent *ude = nullptr;
      while ((ude = ::readdir(hd)) != nullptr) {
        if (ude->d_name[0] == '.') continue;
        const std::string uid = ude->d_name;
        for (const char *sub : {"savedata_prospero", "savedata"}) {
          const std::string sd_root = "/user/home/" + uid + "/" + sub;
          DIR *sd = ::opendir(sd_root.c_str());
          if (!sd) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(sd)) != nullptr) {
            const std::string tid = tde->d_name;
            if (!is_valid_tid(tid)) continue;
            const std::string full = sd_root + "/" + tid;
            struct stat st {};
            if (::stat(full.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            const std::string vpath = "/data/MaxHEN/save_vault/" + uid + "/" + tid + "/" + sub;
            const std::string vpath_legacy = "/data/MaxHEN/save_vault/" + uid + "/" + tid + "/savedata";
            struct stat vst {};
            const bool in_vault =
                (::stat(vpath.c_str(), &vst) == 0 && S_ISDIR(vst.st_mode)) ||
                (::stat(vpath_legacy.c_str(), &vst) == 0 && S_ISDIR(vst.st_mode));
            const char *plat = (std::strcmp(sub, "savedata_prospero") == 0 || tid.rfind("PPSA", 0) == 0) ? "PS5" : "PS4";
            if (!first) j += ",";
            first = false;
            j += "{\"uid\":\"" + json_escape(uid) + "\",\"tid\":\"" + json_escape(tid) +
                 "\",\"platform\":\"" + plat + "\",\"path\":\"" + json_escape(full) +
                 "\",\"in_vault\":" + (in_vault ? "true" : "false") +
                 ",\"mtime\":" + std::to_string(static_cast<long long>(st.st_mtime)) + "}";
          }
          ::closedir(sd);
        }
      }
      ::closedir(hd);
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/saves/delete_live") {
    std::string uid, tid;
    bool keep_vault = true;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !is_safe_segment(uid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid or tid\"}");
      return;
    }
    (void)extract_json_bool(body, "keep_vault", keep_vault);
    if (keep_vault)
      max::daemon::game_profiles::sync_save_vault_for_tid(tid, false);
    const std::string sd = "/user/home/" + uid + "/savedata/" + tid;
    const std::string md = "/user/home/" + uid + "/savedata_meta/" + tid;
    const bool ok = remove_recursive(sd);
    (void)remove_recursive(md);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false,\"message\":\"Delete failed\"}");
    return;
  }

  if (method == "GET" && path == "/api/saves/scan_usb_ps4") {
    std::string j = "{\"ok\":true,\"items\":[";
    bool first = true;
    auto emit_save = [&](const std::string &tid, const std::string &src_path,
                         const std::string &meta_path, const std::string &label) {
      if (!first) j += ",";
      first = false;
      j += "{\"tid\":\"" + json_escape(tid) + "\",\"path\":\"" +
           json_escape(src_path) + "\",\"meta_path\":\"" +
           json_escape(meta_path) + "\",\"label\":\"" +
           json_escape(label) + "\",\"platform\":\"" +
           std::string(tid.rfind("CUSA", 0) == 0 ? "PS4" : "PS5") + "\"}";
    };
    const char *usbs[] = {"/mnt/usb0", "/mnt/usb1"};
    for (const char *usb : usbs) {
      // Standard PS4 USB export: /mnt/usbX/PS4/SAVEDATA/<acct_id>/<CUSAxxxxx>/
      const std::string ps4_root = std::string(usb) + "/PS4/SAVEDATA";
      DIR *ad = ::opendir(ps4_root.c_str());
      if (ad) {
        struct dirent *ade = nullptr;
        while ((ade = ::readdir(ad)) != nullptr) {
          if (ade->d_name[0] == '.') continue;
          const std::string ap = ps4_root + "/" + ade->d_name;
          DIR *td = ::opendir(ap.c_str());
          if (!td) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(td)) != nullptr) {
            const std::string tid = tde->d_name;
            if (!is_valid_tid(tid)) continue;
            const std::string sp = ap + "/" + tid;
            struct stat st {};
            if (::stat(sp.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
              emit_save(tid, sp, "", std::string("PS4 USB (") + ade->d_name + ")");
          }
          ::closedir(td);
        }
        ::closedir(ad);
      }
      // MaxHEN / ps5_savedata_backup USB layout
      const char *subs[] = {"/MaxHEN/backups/savedata", "/ps5_savedata_backup", "/MaxHEN/save_vault"};
      for (const char *sub : subs) {
        const std::string root = std::string(usb) + sub;
        DIR *ud = ::opendir(root.c_str());
        if (!ud) continue;
        struct dirent *ude = nullptr;
        while ((ude = ::readdir(ud)) != nullptr) {
          if (ude->d_name[0] == '.') continue;
          const std::string sd = root + "/" + ude->d_name + "/savedata";
          DIR *td = ::opendir(sd.c_str());
          if (!td) continue;
          struct dirent *tde = nullptr;
          while ((tde = ::readdir(td)) != nullptr) {
            const std::string tid = tde->d_name;
            if (!is_valid_tid(tid)) continue;
            const std::string sp = sd + "/" + tid;
            struct stat st {};
            if (::stat(sp.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
              const std::string mp = root + "/" + ude->d_name + "/savedata_meta/" + tid;
              struct stat mst {};
              emit_save(tid, sp, (::stat(mp.c_str(), &mst) == 0 && S_ISDIR(mst.st_mode)) ? mp : "",
                        std::string("USB Backup (") + ude->d_name + ")");
            }
          }
          ::closedir(td);
        }
        ::closedir(ud);
      }
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/saves/import_ps4") {
    std::string uid, tid, src_path, meta_path;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !extract_json_string(body, "path", src_path) ||
        !is_safe_segment(uid) || !is_valid_tid(tid) || !is_safe_abs_path(src_path)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid, tid, or source path\"}");
      return;
    }
    (void)extract_json_string(body, "meta_path", meta_path);
    const std::string dst_sd = "/user/home/" + uid + "/savedata/" + tid;
    const std::string dst_md = "/user/home/" + uid + "/savedata_meta/" + tid;
    mkdirs_for_parent(dst_sd);
    if (!copy_recursive(src_path, dst_sd, true)) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to copy save into PS5 savedata\"}");
      return;
    }
    if (!meta_path.empty() && is_safe_abs_path(meta_path)) {
      mkdirs_for_parent(dst_md);
      (void)copy_recursive(meta_path, dst_md, true);
    }
    max::daemon::game_profiles::sync_save_vault_for_tid(tid, false);
    send_json(fd, 200, "{\"ok\":true,\"tid\":\"" + json_escape(tid) + "\",\"uid\":\"" + json_escape(uid) + "\"}");
    return;
  }

  if (method == "GET" && path == "/api/saves/vault") {
    send_json(fd, 200, max::daemon::game_profiles::get_save_vault_json());
    return;
  }

  if (method == "POST" && path == "/api/saves/vault_sync") {
    std::string tid;
    if (extract_json_string(body, "tid", tid) && is_valid_tid(tid)) {
      max::daemon::game_profiles::sync_save_vault_for_tid(tid, true);
      send_json(fd, 200, "{\"ok\":true,\"tid\":\"" + json_escape(tid) + "\"}");
      return;
    }
    const int n = max::daemon::game_profiles::sync_all_save_vault();
    send_json(fd, 200, "{\"ok\":true,\"synced\":" + std::to_string(n) + "}");
    return;
  }

  if (method == "POST" && path == "/api/system/open_browser") {
    using LaunchWebBrowserFn = int (*)(const char *, const void *);
    LaunchWebBrowserFn launch_wb = reinterpret_cast<LaunchWebBrowserFn>(
        ::dlsym(RTLD_DEFAULT, "sceSystemServiceLaunchWebBrowser"));
    int rc = -1;
    if (launch_wb) {
      rc = launch_wb("http://127.0.0.1:9080/", nullptr);
    }
    if (rc < 0) {
      const char *browser_tid =
#ifdef PS4
          "NPXS20102";
#else
          "NPXS40013";
#endif
      rc = launch_app_by_tid(browser_tid);
    }
    max_notify(1, "MaxHEN Studio: http://127.0.0.1:9080/");
    send_json(fd, 200,
              rc >= 0 ? "{\"ok\":true,\"launched\":true}"
                      : "{\"ok\":true,\"launched\":false,\"message\":\"Sent URL toast to TV (open Browser or scan QR)\"}");
    return;
  }

  if (method == "POST" && path == "/api/browser/fetch") {
    std::string url;
    bool shields = true;
    if (!extract_json_string(body, "url", url) || url.rfind("http://", 0) != 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Only http:// URLs are supported by proxy\"}");
      return;
    }
    (void)extract_json_bool(body, "shields", shields);
    static constexpr const char *kAdHosts[] = {
        "doubleclick.net", "googlesyndication.com", "google-analytics.com",
        "googletagmanager.com", "adservice.google", "taboola.com",
        "outbrain.com", "popads.net", "propellerads.com", "adnxs.com",
        "criteo.com", "scorecardresearch.com", "facebook.net",
        "amazon-adsystem.com", "pubmatic.com", "rubiconproject.com",
        "openx.net", "adsafeprotected.com", "moatads.com", "zedo.com",
        "revcontent.com", "mgid.com", "exoclick.com", "trafficjunky.com",
        "juicyads.com", "clickadu.com", "adsterra.com"
    };
    auto is_ad_str = [&](const std::string &s) -> bool {
      for (const char *h : kAdHosts) {
        if (s.find(h) != std::string::npos) return true;
      }
      return false;
    };
    if (shields && is_ad_str(url)) {
      send_json(fd, 200, "{\"ok\":true,\"blocked\":true,\"blocked_count\":1,\"html\":\"<h3>🛡️ Blocked by MaxHEN Brave Shields</h3><p>Ad/tracker domain blocked.</p>\"}");
      return;
    }
    (void)::mkdir("/data/MaxHEN/tmp", 0777);
    const std::string tmp_p = "/data/MaxHEN/tmp/browser_page.html";
    std::string err;
    if (!download_http_pkg(url, tmp_p, err, false)) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string html;
    struct stat st {};
    if (::stat(tmp_p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= 1024 * 1024) {
      const int hfd = ::open(tmp_p.c_str(), O_RDONLY);
      if (hfd >= 0) {
        html.resize(static_cast<size_t>(st.st_size));
        if (!html.empty() && !read_at(hfd, 0, html.data(), html.size()))
          html.clear();
        ::close(hfd);
      }
    }
    (void)::unlink(tmp_p.c_str());
    int blocked_count = 0;
    if (shields && !html.empty()) {
      auto strip_tag_with_ad = [&](const char *open_tag, const char *close_tag) {
        size_t pos = 0;
        const size_t olen = std::strlen(open_tag);
        const size_t clen = std::strlen(close_tag);
        while ((pos = html.find(open_tag, pos)) != std::string::npos) {
          const size_t end = html.find(close_tag, pos + olen);
          if (end == std::string::npos) break;
          const std::string seg = html.substr(pos, end + clen - pos);
          if (is_ad_str(seg)) {
            html.erase(pos, end + clen - pos);
            ++blocked_count;
            continue;
          }
          pos = end + clen;
        }
      };
      strip_tag_with_ad("<script", "</script>");
      strip_tag_with_ad("<iframe", "</iframe>");
      // Strip popup window.open hijacks
      size_t wp = 0;
      while ((wp = html.find("window.open(", wp)) != std::string::npos) {
        html.replace(wp, 12, "void(0&&");
        ++blocked_count;
      }
    }
    // Inject <base href="..."> so relative assets resolve
    const size_t hp = html.find("<head>");
    const std::string base_tag = "<base href=\"" + url + "\">";
    if (hp != std::string::npos) html.insert(hp + 6, base_tag);
    else html = base_tag + html;
    send_json(fd, 200,
              "{\"ok\":true,\"blocked\":false,\"blocked_count\":" +
                  std::to_string(blocked_count) + ",\"url\":\"" +
                  json_escape(url) + "\",\"html\":\"" + json_escape(html) + "\"}");
    return;
  }

  if (method == "POST" && path == "/api/system/after_task_power") {
    std::string mode_s;
    (void)extract_json_string(body, "mode", mode_s);
    int mode = 0;
    if (mode_s == "rest") mode = 1;
    else if (mode_s == "shutdown") mode = 2;
    g_post_task_power.store(mode, std::memory_order_release);
    send_json(fd, 200, "{\"ok\":true,\"mode\":" + std::to_string(mode) + "}");
    return;
  }

  if (method == "POST" && path == "/api/pkgs/auto_rename") {
    std::string dir = kPkgStageDir;
    (void)extract_json_string(body, "dir", dir);
    if (!is_safe_abs_path(dir)) dir = kPkgStageDir;
    DIR *d = ::opendir(dir.c_str());
    if (!d) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Directory not found\"}");
      return;
    }
    int renamed = 0;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      const std::string nm = de->d_name;
      if (nm.size() < 5 || strcasecmp(nm.c_str() + nm.size() - 4, ".pkg") != 0)
        continue;
      const std::string full = dir + "/" + nm;
      const PkgMeta meta = inspect_pkg_file(full);
      if (meta.title.empty() && meta.title_id.empty())
        continue;
      std::string clean;
      for (char c : meta.title) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' || c == '_')
          clean.push_back(c);
      }
      while (!clean.empty() && clean.back() == ' ') clean.pop_back();
      if (clean.empty()) clean = meta.title_id;
      std::string new_nm = clean;
      if (!meta.title_id.empty()) {
        new_nm += " [" + meta.title_id;
        if (!meta.version.empty()) new_nm += " v" + meta.version;
        new_nm += "]";
      }
      new_nm += ".pkg";
      if (new_nm == nm) continue;
      const std::string dst = dir + "/" + new_nm;
      if (::rename(full.c_str(), dst.c_str()) == 0)
        ++renamed;
    }
    ::closedir(d);
    send_json(fd, 200, "{\"ok\":true,\"renamed\":" + std::to_string(renamed) + "}");
    return;
  }

  if (method == "POST" && path == "/api/saves/vault_mirror_usb") {
    const int n = max::daemon::game_profiles::mirror_vault_to_usb();
    if (n < 0) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No /mnt/usb0 drive detected\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"mirrored\":" + std::to_string(n) + "}");
    return;
  }

  if (method == "POST" && path == "/api/saves/resign_param") {
    std::string uid, tid, acct_hex;
    if (!extract_json_string(body, "uid", uid) ||
        !extract_json_string(body, "tid", tid) ||
        !is_safe_segment(uid) || !is_valid_tid(tid)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid uid or tid\"}");
      return;
    }
    (void)extract_json_string(body, "account_id", acct_hex);
    uint64_t acct_id = 0;
    if (!acct_hex.empty()) {
      acct_id = std::strtoull(acct_hex.c_str(), nullptr, 16);
    } else {
      using GetAcctFn = int (*)(int, uint64_t *);
      GetAcctFn fn = reinterpret_cast<GetAcctFn>(
          ::dlsym(RTLD_DEFAULT, "sceUserServiceGetAccountId"));
      int fg_uid = 0;
      if (fn && sceUserServiceGetForegroundUser(&fg_uid) == 0)
        (void)fn(fg_uid, &acct_id);
      if (acct_id == 0)
        acct_id = std::strtoull(uid.c_str(), nullptr, 16);
    }
    if (acct_id == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Could not determine target Account ID\"}");
      return;
    }
    const std::string cands[] = {
        "/user/home/" + uid + "/savedata/" + tid + "/sce_sys/param.sfo",
        "/user/home/" + uid + "/savedata_meta/" + tid + "/param.sfo",
    };
    int patched = 0;
    for (const auto &sp : cands) {
      const int sfd = ::open(sp.c_str(), O_RDWR);
      if (sfd < 0) continue;
      struct stat st {};
      if (::fstat(sfd, &st) == 0 && st.st_size >= 20 && st.st_size <= 262144) {
        std::vector<uint8_t> buf(static_cast<size_t>(st.st_size));
        if (read_at(sfd, 0, buf.data(), buf.size()) &&
            buf[0] == 0x00 && buf[1] == 'P' && buf[2] == 'S' && buf[3] == 'F') {
          auto u32le = [&](size_t o) -> uint32_t {
            return static_cast<uint32_t>(buf[o]) |
                   (static_cast<uint32_t>(buf[o + 1]) << 8) |
                   (static_cast<uint32_t>(buf[o + 2]) << 16) |
                   (static_cast<uint32_t>(buf[o + 3]) << 24);
          };
          auto u16le = [&](size_t o) -> uint16_t {
            return static_cast<uint16_t>(buf[o]) |
                   (static_cast<uint16_t>(buf[o + 1]) << 8);
          };
          const uint32_t key_off = u32le(8);
          const uint32_t val_off = u32le(12);
          const uint32_t cnt = u32le(16);
          for (uint32_t i = 0; i < cnt && 20 + i * 16 + 16 <= buf.size(); ++i) {
            const size_t e = 20 + i * 16;
            const uint16_t k_rel = u16le(e);
            const uint32_t d_len = u32le(e + 8);
            const uint32_t d_rel = u32le(e + 12);
            const size_t k_abs = key_off + k_rel;
            const size_t d_abs = val_off + d_rel;
            if (k_abs < buf.size() &&
                std::strcmp(reinterpret_cast<const char *>(&buf[k_abs]), "ACCOUNT_ID") == 0 &&
                d_len >= 8 && d_abs + 8 <= buf.size()) {
              std::memcpy(&buf[d_abs], &acct_id, 8);
              (void)::lseek(sfd, static_cast<off_t>(d_abs), SEEK_SET);
              if (write_all_fd(sfd, &acct_id, 8))
                ++patched;
              break;
            }
          }
        }
      }
      ::close(sfd);
    }
    send_json(fd, patched > 0 ? 200 : 404,
              patched > 0 ? ("{\"ok\":true,\"patched\":" + std::to_string(patched) + "}")
                          : "{\"ok\":false,\"message\":\"No ACCOUNT_ID field found in param.sfo\"}");
    return;
  }

  if (method == "POST" && path == "/api/bridge/scan") {
    char my_ip[64]{};
    if (max_net_get_ip_address(my_ip, sizeof(my_ip)) != 0 || !my_ip[0]) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Local IP unavailable\"}");
      return;
    }
    const std::string ip_s(my_ip);
    const size_t dot = ip_s.find_last_of('.');
    if (dot == std::string::npos) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Invalid local IP\"}");
      return;
    }
    const std::string prefix = ip_s.substr(0, dot + 1);
    std::string j = "{\"ok\":true,\"self_ip\":\"" + json_escape(ip_s) + "\",\"peers\":[";
    bool first = true;
    for (int base = 1; base <= 254; base += 32) {
      struct Probe { int s; std::string ip; bool connected; };
      std::vector<Probe> probes;
      for (int o = base; o < base + 32 && o <= 254; ++o) {
        const std::string tip = prefix + std::to_string(o);
        if (tip == ip_s) continue;
        const int s = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s < 0) continue;
        const int fl = ::fcntl(s, F_GETFL, 0);
        if (fl >= 0) (void)::fcntl(s, F_SETFL, fl | O_NONBLOCK);
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_port = htons(9080);
        (void)::inet_pton(AF_INET, tip.c_str(), &sin.sin_addr);
        (void)::connect(s, reinterpret_cast<sockaddr *>(&sin), sizeof(sin));
        probes.push_back({s, tip, false});
      }
      std::vector<pollfd> pfds(probes.size());
      for (size_t i = 0; i < probes.size(); ++i)
        pfds[i] = {probes[i].s, POLLOUT, 0};
      if (!pfds.empty())
        (void)::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 160);
      for (size_t i = 0; i < probes.size(); ++i) {
        int err = 0;
        socklen_t elen = sizeof(err);
        const bool alive = (pfds[i].revents & POLLOUT) &&
                           ::getsockopt(probes[i].s, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 &&
                           err == 0;
        ::close(probes[i].s);
        if (alive) {
          int st_code = 502;
          std::string resp;
          if (proxy_http_host(probes[i].ip, 9080, "GET", "/api/info", "", st_code, resp) &&
              st_code == 200) {
            std::string plat, fw, ver;
            (void)extract_json_string(resp, "platform", plat);
            (void)extract_json_string(resp, "fw", fw);
            (void)extract_json_string(resp, "version", ver);
            if (!first) j += ",";
            first = false;
            j += "{\"ip\":\"" + json_escape(probes[i].ip) +
                 "\",\"platform\":\"" + json_escape(plat.empty() ? "Console" : plat) +
                 "\",\"fw\":\"" + json_escape(fw) +
                 "\",\"version\":\"" + json_escape(ver) + "\"}";
          }
        }
      }
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "POST" && path == "/api/ntfs/rescan") {
    (void)max::daemon::ntfs_mgr::rescan(true);
    const auto vols = max::daemon::ntfs_mgr::list_volumes();
    std::string j = "{\"ok\":true,\"volumes\":[";
    for (size_t i = 0; i < vols.size(); ++i) {
      if (i > 0) j += ",";
      j += "{\"id\":\"" + json_escape(vols[i].id) + "\",\"label\":\"" +
           json_escape(vols[i].label) + "\",\"device\":\"" +
           json_escape(vols[i].device) + "\",\"total_bytes\":" +
           std::to_string(vols[i].total_bytes) + ",\"free_bytes\":" +
           std::to_string(vols[i].free_bytes) + ",\"writable\":" +
           (vols[i].writable ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(fd, 200, j);
    return;
  }

  if (method == "GET" && path == "/api/ntfs/stream") {
    std::string range_hdr;
    size_t rp = hdr_view.find("\r\nRange:");
    if (rp == std::string_view::npos) rp = hdr_view.find("\r\nrange:");
    if (rp != std::string_view::npos) {
      size_t vs = rp + 8;
      while (vs < hdr_view.size() && hdr_view[vs] == ' ') ++vs;
      const size_t ve = hdr_view.find("\r\n", vs);
      if (ve != std::string_view::npos)
        range_hdr.assign(hdr_view.data() + vs, ve - vs);
    }
    if (!max::daemon::ntfs_mgr::stream_to_http_fd(
            fd, query_param(query, "vol"), query_param(query, "path"),
            query_param(query, "dl") == "1", range_hdr)) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"NTFS file not found\"}");
    }
    return;
  }

  if (method == "POST" && path == "/api/ntfs/install") {
    std::string vol, npath;
    if (!extract_json_string(body, "vol", vol) ||
        !extract_json_string(body, "path", npath) || vol.empty() || npath.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing vol or path\"}");
      return;
    }
    const std::string url = "http://127.0.0.1:9080/api/ntfs/stream?vol=" +
                            url_encode(vol) + "&path=" + url_encode(npath);
    const bool ok =
        max::daemon::install_pkg({url, {}, 0, false}).status ==
        max::daemon::PkgInstallStatus::Started;
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"message\":\"Installing PKG directly from NTFS to internal!\"}"
                 : "{\"ok\":false,\"message\":\"NTFS PKG install failed or ShellUI offline\"}");
    return;
  }

  if (method == "POST" && path == "/api/ntfs/copy") {
    std::string src, dst;
    bool is_dir = false, do_move = false;
    if (!extract_json_string(body, "src", src) ||
        !extract_json_string(body, "dst", dst) || src.empty() || dst.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing src or dst\"}");
      return;
    }
    (void)extract_json_bool(body, "is_dir", is_dir);
    (void)extract_json_bool(body, "move", do_move);
    std::string err;
    bool ok = false;
    const size_t sc = src.find(":/");
    const size_t dc = dst.find(":/");
    if (sc != std::string::npos && dc == std::string::npos && is_safe_abs_path(dst)) {
      const std::string vol = src.substr(0, sc);
      const std::string sub = src.substr(sc + 1);
      ok = max::daemon::ntfs_mgr::copy_to_local(vol, sub, dst, is_dir, err);
      if (ok && do_move)
        (void)max::daemon::ntfs_mgr::remove_path(vol, sub, err);
    } else if (sc == std::string::npos && dc != std::string::npos && is_safe_abs_path(src)) {
      const std::string vol = dst.substr(0, dc);
      const std::string sub = dst.substr(dc + 1);
      ok = max::daemon::ntfs_mgr::copy_from_local(src, vol, sub, is_dir, err);
      if (ok && do_move)
        (void)remove_recursive(src);
    } else {
      err = "One side must be NTFS (ntfs0:/...) and the other internal/external (/data or /mnt/usb0)";
    }
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true}" : ("{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}"));
    return;
  }

  if (method == "POST" && path == "/api/ntfs/delete") {
    std::string vol, npath;
    if (!extract_json_string(body, "vol", vol) ||
        !extract_json_string(body, "path", npath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing vol or path\"}");
      return;
    }
    std::string err;
    const bool ok = max::daemon::ntfs_mgr::remove_path(vol, npath, err);
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true}" : ("{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}"));
    return;
  }

  if (method == "POST" && path == "/api/ntfs/eject") {
    std::string vol;
    if (!extract_json_string(body, "vol", vol)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing vol\"}");
      return;
    }
    const bool ok = max::daemon::ntfs_mgr::eject_volume(vol);
    send_json(fd, ok ? 200 : 404, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  }

  if (method == "GET" && path == "/api/bridge/list") {
    const std::string ip = query_param(query, "ip");
    std::string bpath = query_param(query, "path");
    if (ip.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing peer ip\"}");
      return;
    }
    if (bpath.empty()) bpath = "/data";
    int st_code = 502;
    std::string resp;
    if (!proxy_http_host(ip, 9080, "GET",
                         "/api/fs/list?path=" + url_encode(bpath), "",
                         st_code, resp)) {
      send_json(fd, 502, "{\"ok\":false,\"message\":\"Peer console unreachable on :9080\"}");
      return;
    }
    send_json(fd, st_code, resp);
    return;
  }

  if (method == "POST" && path == "/api/bridge/pull") {
    std::string ip, rpath, ldir;
    bool is_dir = false;
    if (!extract_json_string(body, "ip", ip) ||
        !extract_json_string(body, "remote_path", rpath) ||
        !extract_json_string(body, "local_dir", ldir) ||
        ip.empty() || !is_safe_abs_path(rpath) || !is_safe_abs_path(ldir)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid bridge pull parameters\"}");
      return;
    }
    (void)extract_json_bool(body, "is_dir", is_dir);
    std::vector<FsTaskItem> items;
    if (!is_dir) {
      const size_t sl = rpath.find_last_of('/');
      const std::string nm = (sl == std::string::npos) ? rpath : rpath.substr(sl + 1);
      const std::string url = "http://" + ip + ":9080/api/fs/download?path=" + url_encode(rpath);
      items.push_back({url, ldir + "/" + nm});
    } else {
      const size_t sl = rpath.find_last_of('/');
      const std::string base_nm = (sl == std::string::npos) ? "folder" : rpath.substr(sl + 1);
      struct DirWalk { std::string remote; std::string local; };
      std::vector<DirWalk> stack{{rpath, ldir + "/" + base_nm}};
      while (!stack.empty() && items.size() < 500) {
        const DirWalk cur = std::move(stack.back());
        stack.pop_back();
        mkdirs_for_parent(cur.local + "/x");
        int st_code = 502;
        std::string resp;
        if (!proxy_http_host(ip, 9080, "GET",
                             "/api/fs/list?path=" + url_encode(cur.remote), "",
                             st_code, resp) || st_code != 200)
          continue;
        size_t pos = 0;
        while ((pos = resp.find("\"name\":\"", pos)) != std::string::npos &&
               items.size() < 500) {
          pos += 8;
          const size_t q2 = resp.find('"', pos);
          if (q2 == std::string::npos) break;
          const std::string nm = resp.substr(pos, q2 - pos);
          const size_t dir_k = resp.find("\"dir\":", q2);
          const bool sub_dir = (dir_k != std::string::npos &&
                                dir_k < resp.find('}', q2) &&
                                resp.compare(dir_k + 6, 4, "true") == 0);
          pos = q2 + 1;
          if (nm.empty() || nm == "." || nm == ".." || nm.find('/') != std::string::npos)
            continue;
          if (sub_dir) {
            stack.push_back({cur.remote + "/" + nm, cur.local + "/" + nm});
          } else {
            const std::string url = "http://" + ip + ":9080/api/fs/download?path=" +
                                    url_encode(cur.remote + "/" + nm);
            items.push_back({url, cur.local + "/" + nm});
          }
        }
      }
    }
    if (items.empty()) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"No files found to pull\"}");
      return;
    }
    int st_code = 200;
    std::string err;
    if (!start_fs_task("url_dl", true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
    return;
  }

  if (method == "POST" && path == "/api/bridge/push") {
    std::string ip, lpath, rdir;
    bool is_dir = false;
    if (!extract_json_string(body, "ip", ip) ||
        !extract_json_string(body, "local_path", lpath) ||
        !extract_json_string(body, "remote_dir", rdir) ||
        ip.empty() || !is_safe_abs_path(lpath) || !is_safe_abs_path(rdir)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid bridge push parameters\"}");
      return;
    }
    (void)extract_json_bool(body, "is_dir", is_dir);
    struct PushArgs { std::string ip; std::string lpath; std::string rdir; bool is_dir; };
    auto *args = new PushArgs{ip, lpath, rdir, is_dir};
    pthread_t th{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    auto worker = [](void *vp) -> void * {
      PushArgs *a = static_cast<PushArgs *>(vp);
      std::vector<std::pair<std::string, std::string>> files;
      const size_t sl = a->lpath.find_last_of('/');
      const std::string base_nm = (sl == std::string::npos) ? "file" : a->lpath.substr(sl + 1);
      if (!a->is_dir) {
        files.push_back({a->lpath, base_nm});
      } else {
        std::vector<std::pair<std::string, std::string>> stack{{a->lpath, base_nm}};
        while (!stack.empty() && files.size() < 500) {
          auto cur = std::move(stack.back());
          stack.pop_back();
          DIR *d = ::opendir(cur.first.c_str());
          if (!d) continue;
          struct dirent *de = nullptr;
          while ((de = ::readdir(d)) != nullptr && files.size() < 500) {
            if (de->d_name[0] == '.' &&
                (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
              continue;
            const std::string sp = cur.first + "/" + de->d_name;
            const std::string rp = cur.second + "/" + de->d_name;
            struct stat st {};
            if (::stat(sp.c_str(), &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) stack.push_back({sp, rp});
            else if (S_ISREG(st.st_mode)) files.push_back({sp, rp});
          }
          ::closedir(d);
        }
      }
      constexpr size_t kChunk = 2u * 1024u * 1024u;
      std::vector<char> buf(kChunk);
      for (const auto &[src, rel] : files) {
        struct stat st {};
        if (::stat(src.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        const uint64_t total = static_cast<uint64_t>(st.st_size);
        const int rfd = ::open(src.c_str(), O_RDONLY);
        if (rfd < 0) continue;
        uint64_t off = 0;
        do {
          const ssize_t nr = total == 0 ? 0 : ::read(rfd, buf.data(), buf.size());
          if (nr < 0) break;
          const int s = ::socket(AF_INET, SOCK_STREAM, 0);
          if (s >= 0) {
            struct sockaddr_in sin {};
            sin.sin_family = AF_INET;
            sin.sin_port = htons(9080);
            if (::inet_pton(AF_INET, a->ip.c_str(), &sin.sin_addr) == 1 &&
                ::connect(s, reinterpret_cast<struct sockaddr *>(&sin), sizeof(sin)) == 0) {
              const std::string req =
                  "POST /api/fs/upload_chunk?dir=" + url_encode(a->rdir) +
                  "&rel=" + url_encode(rel) +
                  "&offset=" + std::to_string(off) +
                  "&total=" + std::to_string(total) +
                  " HTTP/1.0\r\nHost: " + a->ip + "\r\nContent-Length: " +
                  std::to_string(nr) + "\r\nConnection: close\r\n\r\n";
              (void)::send(s, req.data(), req.size(), 0);
              size_t soff = 0;
              while (soff < static_cast<size_t>(nr)) {
                const ssize_t w = ::send(s, buf.data() + soff, static_cast<size_t>(nr) - soff, 0);
                if (w <= 0) break;
                soff += static_cast<size_t>(w);
              }
              char rbuf[512];
              while (::recv(s, rbuf, sizeof(rbuf), 0) > 0) {}
            }
            ::close(s);
          }
          off += static_cast<uint64_t>(nr);
        } while (off < total);
        ::close(rfd);
      }
      delete a;
      return nullptr;
    };
    if (pthread_create(&th, &attr, worker, args) != 0) {
      delete args;
      pthread_attr_destroy(&attr);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to start bridge push\"}");
      return;
    }
    pthread_attr_destroy(&attr);
    send_json(fd, 200, "{\"ok\":true,\"message\":\"Pushing to peer console in background\"}");
    return;
  }

  if (method == "POST" && path == "/api/sync/peer") {
    std::string ip, action;
    if (!extract_json_string(body, "ip", ip) || ip.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing peer IP\"}");
      return;
    }
    if (!extract_json_string(body, "action", action))
      action = "ping";
    int st_code = 502;
    std::string resp;
    if (action == "ping") {
      if (!proxy_http_host(ip, 9080, "GET", "/api/info", "", st_code, resp)) {
        send_json(fd, 502, "{\"ok\":false,\"message\":\"Peer MaxHEN unreachable on :9080\"}");
        return;
      }
      send_json(fd, st_code, resp);
      return;
    }
    if (action == "profiles") {
      std::string err;
      (void)::mkdir("/data/MaxHEN", 0777);
      const std::string url = "http://" + ip + ":9080/api/fs/download?path=%2Fdata%2FMaxHEN%2Fprofiles.json";
      if (!download_http_pkg(url, "/data/MaxHEN/profiles.json", err, false)) {
        send_json(fd, 502, "{\"ok\":false,\"message\":\"Failed to pull peer profiles.json\"}");
        return;
      }
      send_json(fd, 200, "{\"ok\":true,\"message\":\"Synced profiles.json from peer\"}");
      return;
    }
    if (action == "cheats") {
      if (!proxy_http_host(ip, 9080, "GET", "/api/fs/list?path=%2Fdata%2FMaxHEN%2Fcheats", "", st_code, resp) ||
          st_code != 200) {
        send_json(fd, 502, "{\"ok\":false,\"message\":\"Failed to list peer cheats\"}");
        return;
      }
      (void)::mkdir("/data/MaxHEN/cheats", 0777);
      int synced = 0;
      size_t pos = 0;
      while ((pos = resp.find("\"name\":\"", pos)) != std::string::npos) {
        pos += 8;
        const size_t q2 = resp.find('"', pos);
        if (q2 == std::string::npos) break;
        const std::string fname = resp.substr(pos, q2 - pos);
        pos = q2 + 1;
        if (fname.empty() || fname.find('/') != std::string::npos || fname == "..")
          continue;
        const std::string dst = "/data/MaxHEN/cheats/" + fname;
        struct stat st {};
        if (::stat(dst.c_str(), &st) == 0)
          continue;
        std::string err;
        const std::string url = "http://" + ip + ":9080/api/fs/download?path=%2Fdata%2FMaxHEN%2Fcheats%2F" + fname;
        if (download_http_pkg(url, dst, err, false))
          ++synced;
      }
      send_json(fd, 200, "{\"ok\":true,\"synced\":" + std::to_string(synced) + "}");
      return;
    }
    send_json(fd, 400, "{\"ok\":false,\"message\":\"Unknown sync action\"}");
    return;
  }

  send_json(fd, 404, "{\"ok\":false,\"message\":\"Not found\"}");
}

void *client_worker(void *arg) {
  const int cfd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  tune_socket(cfd);
  handle_client(cfd);
  close(cfd);
  g_active_conns.fetch_sub(1, std::memory_order_acq_rel);
  return nullptr;
}

void *server_loop(void *) {
  {
    pthread_t sth{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    auto bg = [](void *) -> void * {
      (void)max::daemon::game_profiles::sync_all_save_vault();
      return nullptr;
    };
    (void)pthread_create(&sth, &attr, bg, nullptr);
    pthread_attr_destroy(&attr);
  }
  while (g_running.load(std::memory_order_acquire)) {
    const int lfd = g_listen_fd.load(std::memory_order_acquire);
    if (lfd < 0)
      break;
    struct pollfd pfd {lfd, POLLIN, 0};
    const int prc = poll(&pfd, 1, 250);
    if (prc <= 0)
      continue;
    const int cfd = accept(lfd, nullptr, nullptr);
    if (cfd < 0)
      continue;
    if (g_active_conns.load(std::memory_order_acquire) >= kMaxActiveConns) {
      send_json(cfd, 503, "{\"ok\":false,\"message\":\"Server busy\"}");
      close(cfd);
      continue;
    }
    g_active_conns.fetch_add(1, std::memory_order_acq_rel);
    pthread_t ct{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&ct, &attr, client_worker,
                       reinterpret_cast<void *>(static_cast<intptr_t>(cfd))) != 0) {
      g_active_conns.fetch_sub(1, std::memory_order_acq_rel);
      tune_socket(cfd);
      handle_client(cfd);
      close(cfd);
    }
    pthread_attr_destroy(&attr);
  }
  return nullptr;
}

} // namespace

bool start() noexcept {
  if (g_running.load(std::memory_order_acquire))
    return true;
  g_start_time = std::time(nullptr);

  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return false;
  int yes = 1;
  (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

  struct sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(kDefaultPort));
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 ||
      listen(fd, 8) != 0) {
    LOG_WARN("[remote-pkg] HTTP bind/listen failed on :%d errno=%d",
             kDefaultPort, errno);
    close(fd);
    return false;
  }

  g_listen_fd.store(fd, std::memory_order_release);
  g_running.store(true, std::memory_order_release);
  if (pthread_create(&g_thread, nullptr, server_loop, nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    g_listen_fd.store(-1, std::memory_order_release);
    close(fd);
    return false;
  }
  g_thread_started = true;
  {
    char ip[64] = {};
    if (max_net_get_ip_address(ip, sizeof(ip)) == 0 && ip[0]) {
      (void)::mkdir("/data/MaxHEN", 0777);
      (void)max::daemon::webui_qr::generate_qr_png(
          std::string("http://") + ip + ":9080/", "/data/MaxHEN/webui_qr.png");
    }
  }
  LOG_INFO("[remote-pkg] Web UI listening on http://0.0.0.0:%d/", kDefaultPort);
  return true;
}

void stop() noexcept {
  g_running.store(false, std::memory_order_release);
  const int fd = g_listen_fd.exchange(-1, std::memory_order_acq_rel);
  if (fd >= 0) {
    (void)shutdown(fd, SHUT_RDWR);
    close(fd);
  }
  if (g_thread_started) {
    pthread_join(g_thread, nullptr);
    g_thread_started = false;
  }
}

} // namespace max::daemon::remote_pkg_http
