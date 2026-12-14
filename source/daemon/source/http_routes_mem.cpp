#include "http_routes_internal.hpp"

#include "daemon_gdrive.hpp"
#include "daemon_klog.hpp"
#include "daemon_mem_scan.hpp"
#include "daemon_ntfs.hpp"
#include "daemon_ops.hpp"
#include "daemon_pkg_installer.hpp"
#include "elfldr_remote.h"
#include "game_profiles.hpp"
#include "globalconf.hpp"
#include "http_codec.hpp"
#include "max_cjson.hpp"
#include "miniz.h"
#include "pkg_meta_reader.hpp"
#include "plugin_manager_runtime.hpp"
#include "plugin_ui_bridge_server.hpp"
#include "remote_audio.hpp"
#include "remote_pkg_http.hpp"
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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <strings.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" int sceKernelGetCpuTemperature(int *cputemp);
extern "C" int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);
extern "C" int sceUserServiceGetForegroundUser(int *userId);

namespace max::daemon::remote_pkg_http::detail {

using max::daemon::http::dl_status_name;
using max::daemon::http::extract_json_bool;
using max::daemon::http::extract_json_int;
using max::daemon::http::extract_json_string;
using max::daemon::http::extract_json_u64;
using max::daemon::http::fs_task_op_name;
using max::daemon::http::FsTaskItem;
using max::daemon::http::FsTaskOp;
using max::daemon::http::FsTaskQueue;
using max::daemon::http::FsTaskSnapshot;
using max::daemon::http::HttpRequest;
using max::daemon::http::HttpRouter;
using max::daemon::http::is_safe_abs_path;
using max::daemon::http::is_valid_tid;
using max::daemon::http::json_escape;
using max::daemon::http::parse_fs_task_op;
using max::daemon::http::PkgStreamManager;
using max::daemon::http::PkgStreamReq;
using max::daemon::http::query_param;
using max::daemon::http::sanitize_pkg_name;
using max::daemon::http::url_decode;
using max::daemon::http::url_encode;

void register_mem_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/mem/status", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("POST", "/api/mem/scan", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/mem/next", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/mem/write", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/mem/freeze", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/mem/export", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/mem/aob", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/cheats/auto_adopt", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
}

} // namespace max::daemon::remote_pkg_http::detail
