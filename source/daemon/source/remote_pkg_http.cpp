/* Copyright (C) 2026 MaxHEN
 *
 * Lightweight HTTP server (:9080) for Remote PKG Upload/Install and Web UI
 * customization from any phone or PC browser on the local network.
 */
#include "remote_pkg_http.hpp"
#include "archive_manager.hpp"
#include "http_routes_internal.hpp"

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
#include "dl_queue.hpp"
#include "fs_task_queue.hpp"
#include "http_codec.hpp"
#include "http_router.hpp"
#include "pkg_meta_reader.hpp"
#include "pkg_stream.hpp"
#include "plugin_manager_runtime.hpp"

extern "C" {
#include "sha256.h"
}
#include "plugin_ui_bridge_server.hpp"
#include "remote_audio.hpp"
#include "save_data_store.hpp"
#include "sprx_plugin_manager_runtime.hpp"
#include "webui_qr.hpp"

#include <max/fps_sample.h>
#include <max/fs.h>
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
#if !defined(__ORBIS__) && !defined(PS4)
extern "C" int sceSystemServiceLaunchApp(const char *tid, const char *argv[],
                                         WebUiLncAppParam *param);
#else
extern "C" int sceLncUtilLaunchApp(const char *tid, const char *argv[],
                                   WebUiLncAppParam *param);
#endif

namespace max::daemon::remote_pkg_http {
namespace detail {

int launch_app_by_tid(const char *tid) {
  int uid = 0;
  const int urc = sceUserServiceGetForegroundUser(&uid);
  if (urc != 0) {
    LOG_WARN("[remote-pkg] launch %s: sceUserServiceGetForegroundUser failed rc=0x%08x",
             tid ? tid : "", static_cast<unsigned>(urc));
    return urc < 0 ? urc : -1;
  }
  WebUiLncAppParam param{sizeof(WebUiLncAppParam), uid, 0, 0, 0};
  const char *noargs[] = {nullptr};
#if !defined(__ORBIS__) && !defined(PS4)
  const int rc = sceSystemServiceLaunchApp(tid, noargs, &param);
#else
  const int rc = sceLncUtilLaunchApp(tid, noargs, &param);
#endif
  if (rc < 0) {
    LOG_WARN("[remote-pkg] launch %s failed rc=0x%08x user=0x%x",
             tid ? tid : "", static_cast<unsigned>(rc),
             static_cast<unsigned>(uid));
  } else {
    LOG_INFO("[remote-pkg] launched %s rc=0x%08x user=0x%x",
             tid ? tid : "", static_cast<unsigned>(rc),
             static_cast<unsigned>(uid));
  }
  return rc;
}

constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr size_t kMaxApiBodyBytes = 1024 * 1024;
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

using max::daemon::http::extract_json_bool;
using max::daemon::http::extract_json_int;
using max::daemon::http::extract_json_string;
using max::daemon::http::extract_json_u64;
using max::daemon::http::is_safe_abs_path;
using max::daemon::http::is_valid_tid;
using max::daemon::http::json_escape;
using max::daemon::http::query_param;
using max::daemon::http::sanitize_pkg_name;
using max::daemon::http::url_decode;
using max::daemon::http::url_encode;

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

bool is_safe_segment(std::string_view s) {
  return !s.empty() && s != "." && s != ".." &&
         s.find('/') == std::string_view::npos &&
         s.find('\\') == std::string_view::npos &&
         s.find("..") == std::string_view::npos;
}

bool is_protected_root(const std::string &p) {
  return p == "/" || p == "/data" || p == "/user" || p == "/mnt" ||
         p == "/system" || p == "/system_ex" || p == "/dev";
}

bool is_protected_resolved_path(const std::string &p) {
  if (is_protected_root(p))
    return true;
  if (p.empty() || p[0] != '/')
    return true;
  auto check_resolved = [&](const char *resolved, const std::string &suffix) {
    std::string full = std::string(resolved) + suffix;
    while (full.size() > 1 && full[0] == '/' && full[1] == '/')
      full.erase(0, 1);
    auto under = [&](const std::string &root) {
      return full == root || full.rfind(root + "/", 0) == 0;
    };
    return is_protected_root(full) || under("/system") ||
           under("/system_ex") || under("/dev");
  };
  std::string cur = p;
  while (cur.size() > 1 && cur.back() == '/')
    cur.pop_back();
  std::string suffix;
  char resolved[4096]{};
  while (!cur.empty()) {
    if (::realpath(cur.c_str(), resolved) != nullptr)
      return check_resolved(resolved, suffix);
    const size_t sl = cur.find_last_of('/');
    if (sl == std::string::npos)
      break;
    suffix = cur.substr(sl) + suffix;
    if (sl == 0) {
      if (::realpath("/", resolved) != nullptr)
        return check_resolved(resolved, suffix);
      break;
    }
    cur.resize(sl);
  }
  return false;
}

using max::daemon::http::DlQueue;
using max::daemon::http::DlQueueHooks;
using max::daemon::http::DlQueueItem;
using max::daemon::http::FsTaskHooks;
using max::daemon::http::FsTaskItem;
using max::daemon::http::FsTaskQueue;
using max::daemon::http::FsTaskSnapshot;
using max::daemon::http::PkgStreamManager;
using max::daemon::http::PkgStreamReq;
using max::daemon::http::PkgStreamSession;

void get_fs_space(const std::string &p, uint64_t &free_b, uint64_t &total_b) {
  free_b = 0;
  total_b = 0;
  struct statvfs sv {};
  if (::statvfs(p.c_str(), &sv) == 0) {
    free_b = static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize;
    total_b = static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize;
  }
}

void maybe_trigger_post_task_power();


FsTaskQueue &fs_task_queue() {
  static FsTaskQueue q([]() {
    FsTaskHooks h;
    h.unzip = [](const FsTaskItem &it, int &cnt, std::string &e, bool tr) {
      return extract_archive_any({it.from, it.to, it.password, it.delete_after},
                                 cnt, e, tr ? &fs_task_queue() : nullptr);
    };
    h.zip = [](const FsTaskItem &it, std::string &e, bool tr) {
      return compress_archive_any({it.from, it.to, it.split_bytes}, e,
                                  tr ? &fs_task_queue() : nullptr);
    };
    h.url_dl = [](const std::string &u, const std::string &d, std::string &e,
                  bool tr) { return download_http_pkg(u, d, e, tr); };
    h.install_pkg = [](const std::string &p) {
      const auto res = max::daemon::install_pkg({p, {}, 0, false});
      if (res.status == max::daemon::PkgInstallStatus::Started &&
          g_settings.snapshot().pkg_delete_after) {
        max::daemon::schedule_post_install_cleanup(res, true);
      }
    };
    h.on_complete = []() { maybe_trigger_post_task_power(); };
    return h;
  }());
  return q;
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

PkgStreamManager &pkg_stream_mgr() {
  static PkgStreamManager mgr;
  return mgr;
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
    fs_task_queue().set_totals(cl, 1);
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
    ok = FsTaskQueue::write_all_fd(fd, hdr.data() + body_off, init_len);
    if (ok && track_task)
      fs_task_queue().add_progress(static_cast<uint64_t>(init_len), 0);
  }
  while (ok) {
    if (track_task && fs_task_queue().is_cancelled()) {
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
    ok = FsTaskQueue::write_all_fd(fd, buf.data(), static_cast<size_t>(n));
    if (ok && track_task)
      fs_task_queue().add_progress(static_cast<uint64_t>(n), 0);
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
  json += "\"overlay_time\":" + std::string(cfg.overlay_time ? "true" : "false") + ",";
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
  json += "\"power_skip_rest\":" +
          std::string(cfg.power_skip_rest ? "true" : "false") + ",";
  json += "\"debug_no_rest\":" +
          std::string(cfg.debug_no_rest ? "true" : "false") + ",";
  json += "\"browser_fullscreen\":" +
          std::string(cfg.browser_fullscreen ? "true" : "false") + ",";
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

bool sha256_file_hex(const std::string &path, std::string &out_hex) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
  SHA256_CTX ctx{};
  sha256_init(&ctx);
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
    sha256_update(&ctx, buf.data(), static_cast<size_t>(n));
    (void)posix_fadvise(fd, off, static_cast<off_t>(n), POSIX_FADV_DONTNEED);
    off += static_cast<off_t>(n);
  }
  ::close(fd);
  uint8_t digest[SHA256_BLOCK_SIZE]{};
  sha256_final(&ctx, digest);
  char hex[65]{};
  for (int i = 0; i < SHA256_BLOCK_SIZE; ++i)
    std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
  out_hex = hex;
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
    fs_task_queue().set_totals(tot_b, num);
  }
  bool ok = true;
  for (mz_uint i = 0; i < num; ++i) {
    if (track_task && fs_task_queue().is_cancelled()) {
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
        fs_task_queue().add_progress(0, 1);
      continue;
    }
    if (track_task)
      fs_task_queue().set_current_file(rel);
    mkdirs_for_parent(full);
    if (!mz_zip_reader_extract_to_file(&za, i, full.c_str(), 0)) {
      err = "Extract failed: " + rel;
      ok = false;
      break;
    }
    if (track_task)
      fs_task_queue().add_progress(st.m_uncomp_size, 1);
    out_files++;
  }
  mz_zip_reader_end(&za);
  return ok;
}

bool zip_add_recursive(mz_zip_archive &za, const std::string &src,
                       const std::string &rel_base, bool track_task) {
  if (track_task && fs_task_queue().is_cancelled())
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
    fs_task_queue().set_current_file(rel_base);
  const bool ok = mz_zip_writer_add_file(&za, rel_base.c_str(), src.c_str(), nullptr, 0,
                                         MZ_DEFAULT_COMPRESSION) != 0;
  if (ok && track_task)
    fs_task_queue().add_progress(static_cast<uint64_t>(st.st_size), 1);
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
    err = (track_task && fs_task_queue().is_cancelled())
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
    const std::string full =
        (dir_path == "/" ? "/" : dir_path + "/") + items[i].name;
    const max::daemon::EntryTitleInfo tinfo =
        max::daemon::resolve_entry_title_info(full, items[i].is_dir);
    json += "{\"name\":\"" + json_escape(items[i].name) + "\",\"dir\":" +
            (items[i].is_dir ? "true" : "false") +
            ",\"size\":" + std::to_string(items[i].size);
    if (!tinfo.title.empty())
      json += ",\"title\":\"" + json_escape(tinfo.title) + "\"";
    if (tinfo.has_icon)
      json += ",\"has_icon\":true";
    json += "}";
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

void handle_fs_download(int fd, const std::string &file_path, bool inline_view,
                        const std::string &range_hdr) {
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
  if (hn > 0 && !FsTaskQueue::write_all_fd(fd, hdr, static_cast<size_t>(hn))) {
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

void parse_sfo_bytes(const uint8_t *sfo, size_t sfo_sz, SfoFields &out) {
  const max::daemon::SfoMetadata parsed = max::daemon::parse_sfo_bytes(sfo, sfo_sz);
  if (!parsed.valid)
    return;
  out.title = parsed.title;
  if (!parsed.title_id.empty())
    out.title_id = parsed.title_id;
  out.category = parsed.category;
  out.version = parsed.version;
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
  if (hn <= 0 || !FsTaskQueue::write_all_fd(fd, hdr, static_cast<size_t>(hn))) {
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
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : content) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  char vbuf[20]{};
  std::snprintf(vbuf, sizeof(vbuf), "%016llx", static_cast<unsigned long long>(h));
  const bool has_bom =
      (content.size() >= 3 && static_cast<unsigned char>(content[0]) == 0xEF &&
       static_cast<unsigned char>(content[1]) == 0xBB &&
       static_cast<unsigned char>(content[2]) == 0xBF);
  if (has_bom)
    content.erase(0, 3);
  const bool has_crlf = (content.find("\r\n") != std::string::npos);
  send_json(fd, 200,
            "{\"ok\":true,\"version\":\"" + std::string(vbuf) +
                "\",\"bom\":" + (has_bom ? "true" : "false") +
                ",\"eol\":\"" + (has_crlf ? "CRLF" : "LF") +
                "\",\"content\":\"" + json_escape(content) + "\"}");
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
    ok = FsTaskQueue::write_all_fd(out_fd, req.data() + body_off, take);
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
    ok = FsTaskQueue::write_all_fd(out_fd, io_buf.data(), static_cast<size_t>(n));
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

DlQueue &dl_queue() {
  static DlQueue q([]() {
    DlQueueHooks h;
    h.stage_dir = kPkgStageDir;
    h.download = [](const std::string &u, const std::string &d,
                    std::string &e) { return download_http_pkg(u, d, e, false); };
    h.install_pkg_ex = [](const std::string &p, bool delete_after) {
      const auto res = max::daemon::install_pkg({p, {}, 0, false});
      if (res.status != max::daemon::PkgInstallStatus::Started)
        return false;
      if (delete_after)
        max::daemon::schedule_post_install_cleanup(res, true);
      return true;
    };
    h.on_idle = []() { maybe_trigger_post_task_power(); };
    return h;
  }());
  return q;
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
  const std::string body =
      g_np_title + "\n" + g_np_artist + "\n" + g_np_album + "\n" + g_np_cover + "\n";
  if (write_file_atomic("/data/MaxHEN/now_playing.txt", body.data(),
                        body.size())) {
    (void)::chmod("/data/MaxHEN/now_playing.txt", 0666);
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
    if (write_file_atomic(dest, img.data(), img.size())) {
      (void)::chmod(dest, 0666);
      g_np_cover = std::string("/user") + dest;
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

struct RouterBundle {
  max::daemon::http::HttpRouter api;
  max::daemon::http::HttpRouter stream;
};

const RouterBundle &routers() {
  static const RouterBundle bundle = []() {
    RouterBundle b;
    register_fs_routes(b.api, b.stream);
    register_pkg_routes(b.api, b.stream);
    register_system_routes(b.api, b.stream);
    register_mem_routes(b.api);
    register_gdrive_routes(b.api);
    return b;
  }();
  return bundle;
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
  const size_t sp2 =
      sp1 == std::string_view::npos ? sp1 : req_line.find(' ', sp1 + 1);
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
  if (cl_pos != std::string_view::npos)
    content_len = std::strtoull(hdr_view.data() + cl_pos + 15, nullptr, 10);
  const size_t body_off = hdr_end + 4;

  max::daemon::http::HttpRequest hreq{};
  hreq.fd = fd;
  hreq.method = std::string(method);
  hreq.path = std::string(path);
  hreq.query = std::string(query);
  hreq.headers = std::string(hdr_view);
  hreq.raw_req = &req;
  hreq.body_off = body_off;
  hreq.content_len = content_len;

  const RouterBundle &rb = routers();
  if (rb.stream.dispatch(hreq))
    return;

  if (req.size() > body_off)
    hreq.body.assign(req.data() + body_off, req.size() - body_off);
  while (hreq.body.size() < content_len && hreq.body.size() < kMaxApiBodyBytes) {
    const size_t want = static_cast<size_t>(
        std::min<uint64_t>(sizeof(tmp), content_len - hreq.body.size()));
    const ssize_t n = recv(fd, tmp, want, 0);
    if (n <= 0)
      break;
    hreq.body.append(tmp, static_cast<size_t>(n));
  }

  if (rb.api.dispatch(hreq))
    return;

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
      static constexpr const char kBusyResp[] =
          "HTTP/1.1 503 Service Unavailable\r\n"
          "Content-Type: application/json\r\n"
          "Connection: close\r\n\r\n"
          "{\"ok\":false,\"message\":\"Server busy (thread limit)\"}";
      (void)send(cfd, kBusyResp, sizeof(kBusyResp) - 1, 0);
      close(cfd);
    }
    pthread_attr_destroy(&attr);
  }
  return nullptr;
}

} // namespace detail

using namespace detail;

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
