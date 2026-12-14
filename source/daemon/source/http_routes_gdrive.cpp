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

void register_gdrive_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/gdrive/status", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    send_json(fd, 200, max::daemon::gdrive::status_json());
    return;
  });
  (void)api.register_route("POST", "/api/gdrive/config", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string cid, csec, msg;
    (void)extract_json_string(body, "client_id", cid);
    (void)extract_json_string(body, "client_secret", csec);
    const bool ok = max::daemon::gdrive::save_config(cid, csec, msg);
    send_json(fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/gdrive/auto_sync", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/gdrive/auth", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    std::string out_json, err;
    if (max::daemon::gdrive::start_device_auth(out_json, err)) {
      send_json(fd, 200, out_json);
    } else {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
    }
    return;
  });
  (void)api.register_route("POST", "/api/gdrive/disconnect", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
    std::string msg;
    const bool ok = max::daemon::gdrive::disconnect(msg);
    send_json(fd, 200,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"message\":\"" + json_escape(msg) + "\"}");
    return;
  });
  (void)api.register_route("GET", "/api/gdrive/files", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("POST", "/api/gdrive/backup", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/gdrive/restore", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
}

} // namespace max::daemon::remote_pkg_http::detail
