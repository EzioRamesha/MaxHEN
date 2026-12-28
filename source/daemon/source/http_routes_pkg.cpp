#include "http_routes_internal.hpp"
#include "atomic_fs.hpp"
#include "max_thread.hpp"

#include "archive_manager.hpp"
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
#include "ps5_backport_engine.hpp"
#include "backport_overlay.hpp"
#include "ps5_image_reader.hpp"
#include "ps5_pkg_builder.hpp"

#if !defined(__ORBIS__) && !defined(PS4) && !defined(MAX_HOST_TEST)
extern "C" {
struct OrbisKernelSwVersion;
int sceKernelGetProsperoSystemSwVersion(OrbisKernelSwVersion *) __attribute__((weak));
}
#endif

namespace {
uint32_t detect_prospero_host_fw() {
#if !defined(__ORBIS__) && !defined(PS4) && !defined(MAX_HOST_TEST)
  struct ProsperoSwVersion {
    uint64_t pad0;
    char version_str[0x1C];
    uint32_t version;
    uint64_t pad1;
    uint8_t extra[16];
  } sv{};
  static_assert(offsetof(ProsperoSwVersion, version) == 36, "version offset");
  static_assert(sizeof(ProsperoSwVersion) >= 48, "ProsperoSwVersion size");
  if (sceKernelGetProsperoSystemSwVersion &&
      sceKernelGetProsperoSystemSwVersion(
          reinterpret_cast<OrbisKernelSwVersion *>(&sv)) == 0 &&
      sv.version != 0) {
    return (sv.version >> 16);
  }
#endif
  return 0;
}
} // namespace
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
#include <netdb.h>
#include <sys/socket.h>
#include <max/version.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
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
#include <sys/statvfs.h>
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

void register_pkg_routes(HttpRouter &api, HttpRouter &stream) {
  (void)api.register_route("GET", "/api/pkg/preview", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
    handle_pkg_preview(fd, query_param(query, "path"));
    return;
  });
  (void)api.register_route("GET", "/api/pkg/sdk_info", [](const HttpRequest &rq) {
    const std::string file_path = query_param(rq.query, "path");
    if (!is_safe_abs_path(file_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const max::daemon::PkgContainerInfo m =
        max::daemon::inspect_pkg_container(file_path);
    if (!m.valid) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Not a valid PKG\"}");
      return;
    }
    std::string json = "{\"ok\":true";
    json += ",\"title\":\"" + json_escape(m.title) + "\"";
    json += ",\"title_id\":\"" + json_escape(m.title_id) + "\"";
    json += ",\"version\":\"" + json_escape(m.version) + "\"";
    json += ",\"sdk_version\":\"" + json_escape(m.sdk_version) + "\"";
    json += ",\"required_fw\":\"" + json_escape(m.required_fw) + "\"";
    json += "}";
    send_json(rq.fd, 200, json);
  });
  (void)api.register_route("GET", "/api/pkg/icon", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
    handle_pkg_icon(fd, query_param(query, "path"));
    return;
  });
  (void)api.register_route("GET", "/api/pkg/entry", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
    handle_pkg_entry(fd, query_param(query, "path"), query_param(query, "id"));
    return;
  });
  (void)stream.register_route("POST", "/api/upload", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
  [[maybe_unused]] const size_t body_off = rq.body_off;
  [[maybe_unused]] const uint64_t content_len = rq.content_len;
    const std::string name = sanitize_pkg_name(query_param(query, "name"));
    const bool do_install = query_param(query, "install") != "0";
    const std::string force_q = query_param(query, "force");
    const bool force_upload = (force_q == "1" || force_q == "true");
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
      const auto inst_res =
          max::daemon::install_pkg({dest, {}, 0, force_upload});
      installed = (inst_res.status == max::daemon::PkgInstallStatus::Started);
      if (installed && g_settings.snapshot().pkg_delete_after) {
        max::daemon::schedule_post_install_cleanup(inst_res, true);
      }
    }
    send_json(fd, 200,
              installed ? "{\"ok\":true,\"message\":\"Uploaded & install started!\"}"
                        : ("{\"ok\":true,\"message\":\"Uploaded to " + json_escape(target_dir) + "\"}"));
    return;
  });
  (void)api.register_route("POST", "/api/remote/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/install-url", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
    bool force_reinstall = false;
    (void)extract_json_bool(body, "install", do_install);
    (void)extract_json_bool(body, "force", force_reinstall);
    if (do_install) {
      std::string install_url = url;
      // Resolve up to 5 HTTP 30x redirects so AppInstUtil/BGFT gets the final URL.
      for (int hop = 0; hop < 5; ++hop) {
        if (install_url.rfind("http://", 0) != 0)
          break;
        const size_t hp = 7;
        const size_t sp = install_url.find('/', hp);
        const std::string hostport =
            (sp == std::string::npos) ? install_url.substr(hp)
                                      : install_url.substr(hp, sp - hp);
        const std::string req_path =
            (sp == std::string::npos) ? "/" : install_url.substr(sp);
        std::string host = hostport;
        uint16_t port = 80;
        const size_t cp = hostport.rfind(':');
        if (cp != std::string::npos) {
          host = hostport.substr(0, cp);
          port = static_cast<uint16_t>(std::atoi(hostport.substr(cp + 1).c_str()));
          if (port == 0)
            port = 80;
        }
        int resp_code = 0;
        std::string resp_hdrs;
        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *res = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) == 0 && res) {
          const int s = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
          if (s >= 0) {
            struct timeval tv{3, 0};
            (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            if (::connect(s, res->ai_addr, res->ai_addrlen) == 0) {
              const std::string req = "HEAD " + req_path + " HTTP/1.1\r\nHost: " +
                                      hostport + "\r\nConnection: close\r\n\r\n";
              (void)FsTaskQueue::write_all_fd(s, req.data(), req.size());
              char hbuf[2048]{};
              const ssize_t rn = ::recv(s, hbuf, sizeof(hbuf) - 1, 0);
              if (rn > 0) {
                resp_hdrs.assign(hbuf, static_cast<size_t>(rn));
                const size_t sp1 = resp_hdrs.find(' ');
                if (sp1 != std::string::npos)
                  resp_code = std::atoi(resp_hdrs.c_str() + sp1 + 1);
              }
            }
            ::close(s);
          }
          freeaddrinfo(res);
        }
        if (resp_code < 300 || resp_code >= 400)
          break;
        const size_t lp = resp_hdrs.find("\nLocation:");
        const size_t lp2 = (lp != std::string::npos) ? lp : resp_hdrs.find("\nlocation:");
        if (lp2 == std::string::npos)
          break;
        size_t vs = lp2 + 10;
        while (vs < resp_hdrs.size() && (resp_hdrs[vs] == ' ' || resp_hdrs[vs] == '\t'))
          ++vs;
        size_t ve = resp_hdrs.find_first_of("\r\n", vs);
        if (ve == std::string::npos)
          ve = resp_hdrs.size();
        const std::string loc = resp_hdrs.substr(vs, ve - vs);
        if (loc.rfind("http://", 0) == 0)
          install_url = loc;
        else
          break;
      }
      const size_t qpos = install_url.find_first_of("?#");
      const std::string base_part =
          (qpos == std::string::npos) ? install_url : install_url.substr(0, qpos);
      if (base_part.size() < 4 ||
          strcasecmp(base_part.c_str() + base_part.size() - 4, ".pkg") != 0) {
        install_url += (install_url.find('?') == std::string::npos) ? "?.pkg"
                                                                     : "&.pkg";
      }
      const auto inst_res =
          max::daemon::install_pkg({install_url, {}, 0, force_reinstall});
      const bool ok = (inst_res.status == max::daemon::PkgInstallStatus::Started);
      send_json(fd, ok ? 200 : 500,
                ok ? "{\"ok\":true,\"async\":false,\"message\":\"Background install started (check Notifications)\"}"
                   : "{\"ok\":false,\"message\":\"" +
                         json_escape(inst_res.message.empty()
                                         ? std::string("Package install failed")
                                         : inst_res.message) +
                         "\"}");
      return;
    }
    const size_t sl = url.find_last_of('/');
    const std::string name = sanitize_pkg_name(
        sl == std::string::npos ? "remote.pkg" : url.substr(sl + 1));
    const std::string dest = std::string(kPkgStageDir) + "/" + name;
    (void)mkdir(kPkgStageDir, 0777);
    int st_code = 200;
    std::string err;
    if (!fs_task_queue().start(FsTaskOp::UrlDl, true, {{url, dest}}, false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true,\"message\":\"Downloading in background\"}");
    return;
  });
  (void)api.register_route("POST", "/api/pkg/stream_init", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string name, content_id;
    uint64_t sz = 0;
    if (!extract_json_string(body, "name", name) || name.empty() ||
        !extract_json_u64(body, "size", sz) || sz == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing PKG name or size\"}");
      return;
    }
    bool force_reinstall = false;
    (void)extract_json_string(body, "content_id", content_id);
    (void)extract_json_bool(body, "force", force_reinstall);
    const std::string clean_name = sanitize_pkg_name(name);
    if (clean_name.size() < 5) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid PKG filename\"}");
      return;
    }
    std::string installed_tid;
    if (!force_reinstall &&
        pkg_stream_mgr().is_base_game_installed(clean_name, installed_tid)) {
      send_json(fd, 409,
                "{\"ok\":false,\"already_installed\":true,\"tid\":\"" +
                    json_escape(installed_tid) +
                    "\",\"message\":\"Already installed (" +
                    json_escape(installed_tid) + ")\"}");
      return;
    }
    auto sess = pkg_stream_mgr().create_session(clean_name, sz);
    const std::string url = "http://127.0.0.1:" + std::to_string(kDefaultPort) +
                            "/api/pkg/stream/" + sess->id + "/" + url_encode(clean_name);
    // Return stream session ID immediately so the browser starts polling
    // /api/pkg/stream_next before AppInstUtil issues its synchronous HEAD/GET.
    send_json(fd, 200, "{\"ok\":true,\"id\":\"" + json_escape(sess->id) + "\"}");
    (void)max::daemon::spawn_detached_with_stack(
        [url, content_id, sz, force_reinstall, sess]() {
      usleep(120000);
      const bool ok =
          max::daemon::install_pkg({url, content_id, sz, force_reinstall}).status ==
          max::daemon::PkgInstallStatus::Started;
      if (!ok) {
        pkg_stream_mgr().stop_session(sess->id);
      }
    });
    return;
  });
  (void)api.register_route("POST", "/api/pkg/stream_data", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
  [[maybe_unused]] const std::string &body = rq.body;
    const std::string sid = query_param(query, "id");
    const uint64_t rid = std::strtoull(query_param(query, "req_id").c_str(), nullptr, 10);
    if (!pkg_stream_mgr().supply_data(sid, rid, body)) {
      send_json(fd, 404, "{\"ok\":false}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  {
    auto handler = [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view method = rq.method;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view hdr_view = rq.headers;
    const std::string_view rest = path.substr(16);
    const size_t sl = rest.find('/');
    const std::string sid(sl == std::string_view::npos ? rest : rest.substr(0, sl));
    auto sess = pkg_stream_mgr().find_session(sid);
    if (!sess) {
      send_json(fd, 404, "{\"ok\":false,\"message\":\"Stream session not found\"}");
      return;
    }
    const uint64_t total = sess->size;
    const auto range = PkgStreamManager::parse_byte_range(hdr_view, total);
    if (!range.valid) {
      const char resp416[] = "HTTP/1.1 416 Range Not Satisfiable\r\nConnection: close\r\n\r\n";
      (void)FsTaskQueue::write_all_fd(fd, resp416, sizeof(resp416) - 1);
      return;
    }
    const uint64_t span = (range.end - range.start) + 1;
    char hbuf[512]{};
    const int hlen = range.has_range
        ? std::snprintf(
              hbuf, sizeof(hbuf),
              "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
              "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
              "Content-Length: %llu\r\nConnection: close\r\n\r\n",
              static_cast<unsigned long long>(range.start),
              static_cast<unsigned long long>(range.end),
              static_cast<unsigned long long>(total),
              static_cast<unsigned long long>(span))
        : std::snprintf(
              hbuf, sizeof(hbuf),
              "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
              "Accept-Ranges: bytes\r\nContent-Length: %llu\r\nConnection: close\r\n\r\n",
              static_cast<unsigned long long>(span));
    if (hlen <= 0 || !FsTaskQueue::write_all_fd(fd, hbuf, static_cast<size_t>(hlen)))
      return;
    if (method == "HEAD")
      return;

    constexpr uint64_t kStreamChunk = 1024ULL * 1024ULL;
    uint64_t cur = range.start;
    while (cur <= range.end) {
      const uint64_t want = std::min<uint64_t>(kStreamChunk, (range.end - cur) + 1);
      std::string chunk;
      if (!pkg_stream_mgr().request_chunk(sess, cur, want, 25, chunk) ||
          !FsTaskQueue::write_all_fd(fd, chunk.data(), chunk.size())) {
        return;
      }
      cur += want;
    }
    return;
    };
    (void)api.register_prefix("HEAD", "/api/pkg/stream/", handler);
    (void)api.register_prefix("GET", "/api/pkg/stream/", handler);
  }
  (void)api.register_route("POST", "/api/pkgs/install", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (ok) {
      max::daemon::schedule_post_install_cleanup(
          inst_res, g_settings.snapshot().pkg_delete_after);
    }
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true,\"message\":\"Install started\"}"
                 : "{\"ok\":false,\"message\":\"" +
                       json_escape(inst_res.message) + "\"}");
    return;
  });
  (void)api.register_route("GET", "/api/pkgs/status", [](const HttpRequest &rq) {
    send_json(rq.fd, 200, max::daemon::pkg_install_status_json());
    return;
  });
  (void)api.register_route("GET", "/api/pkgs/icon", [](const HttpRequest &rq) {
    const std::string p = query_param(rq.query, "path");
    if (!is_safe_abs_path(p)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    std::vector<uint8_t> png;
    struct stat st {};
    if (::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
      std::string ip = p + "/sce_sys/icon0.png";
      if (::stat(ip.c_str(), &st) != 0)
        ip = p + "/icon0.png";
      const int fd = ::open(ip.c_str(), O_RDONLY);
      if (fd >= 0) {
        struct stat ist {};
        if (::fstat(fd, &ist) == 0 && ist.st_size > 8 &&
            ist.st_size <= 4 * 1024 * 1024) {
          png.resize(static_cast<size_t>(ist.st_size));
          if (!read_at(fd, 0, png.data(), png.size()))
            png.clear();
        }
        ::close(fd);
      }
    } else {
      if (!max::daemon::extract_pkg_icon_png(p, png))
        (void)max::daemon::ps5_pkg::extract_ps5_image_icon_png(p, png);
    }
    if (png.empty()) {
      send_json(rq.fd, 404, "{\"ok\":false,\"message\":\"No icon0.png\"}");
      return;
    }
    send_response(rq.fd, 200, "OK", "image/png",
                  reinterpret_cast<const char *>(png.data()), png.size());
    return;
  });
  (void)api.register_route("GET", "/api/pkgs/inspect_dir", [](const HttpRequest &rq) {
    const std::string dir_path = query_param(rq.query, "path");
    const std::string out_q = query_param(rq.query, "out");
    if (!is_safe_abs_path(dir_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid folder path\"}");
      return;
    }
    const auto d = max::daemon::ps5_pkg::inspect_ps5_build_source(
        dir_path, out_q, "/data/MaxHEN");
    if (!d.ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"" + json_escape(d.error) + "\"}");
      return;
    }
    std::string json = "{\"ok\":true";
    if (!d.format.empty())
      json += ",\"format\":\"" + json_escape(d.format) + "\"";
    json += ",\"title\":\"" + json_escape(d.title) + "\""
            ",\"title_id\":\"" + json_escape(d.title_id) + "\""
            ",\"content_id\":\"" + json_escape(d.content_id) + "\""
            ",\"version\":\"" + json_escape(d.version) + "\""
            ",\"sdk_version\":\"" + json_escape(d.sdk_version) + "\""
            ",\"required_fw\":\"" + json_escape(d.required_fw) + "\""
            ",\"stage_dir\":\"" + json_escape(d.recommended_stage_dir) + "\""
            ",\"has_icon\":" + std::string(d.has_icon ? "true" : "false") +
            ",\"eboot_status\":\"" + json_escape(d.eboot_status) + "\""
            ",\"has_keystone\":" + std::string(d.has_keystone ? "true" : "false") +
            ",\"has_dds\":" + std::string(d.has_dds ? "true" : "false") +
            ",\"out_free_bytes\":" + std::to_string(d.out_free_bytes) +
            ",\"temp_free_bytes\":" + std::to_string(d.temp_free_bytes) +
            ",\"bytes\":" + std::to_string(d.bytes) +
            ",\"files\":" + std::to_string(d.files) + "}";
    send_json(rq.fd, 200, json);
  });
  (void)api.register_route("POST", "/api/pkgs/build", [](const HttpRequest &rq) {
    max::daemon::ps5_pkg::Ps5PkgBuildOptions opts{};
    bool auto_install = false;
    bool delete_after_install = false;
    if (!extract_json_string(rq.body, "source_dir", opts.source_dir) ||
        !extract_json_string(rq.body, "output_path", opts.output_path) ||
        !is_safe_abs_path(opts.source_dir) || !is_safe_abs_path(opts.output_path) ||
        is_protected_resolved_path(opts.output_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid source or output path\"}");
      return;
    }
    (void)extract_json_string(rq.body, "content_id", opts.content_id);
    (void)extract_json_string(rq.body, "title", opts.title_override);
    (void)extract_json_string(rq.body, "version", opts.version_override);
    (void)extract_json_string(rq.body, "category", opts.category_override);
    (void)extract_json_string(rq.body, "target_content_id", opts.target_content_id);
    (void)extract_json_string(rq.body, "required_fw", opts.required_fw_override);
    (void)extract_json_string(rq.body, "backport_fw", opts.backport_fw);
    if (opts.backport_fw == "auto") {
      const uint32_t majmin = detect_prospero_host_fw();
      if (majmin != 0) {
        char fwbuf[16]{};
        std::snprintf(fwbuf, sizeof(fwbuf), "%02x.%02x",
                      (majmin >> 8) & 0xFFu, majmin & 0xFFu);
        opts.backport_fw = fwbuf;
      }
    }
    (void)extract_json_string(rq.body, "archive_password", opts.archive_password);
    std::string stage_tmp;
    if (extract_json_string(rq.body, "stage_dir", stage_tmp) && !stage_tmp.empty()) {
      if (!is_safe_abs_path(stage_tmp) || is_protected_resolved_path(stage_tmp)) {
        send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid stage_dir\"}");
        return;
      }
      opts.stage_dir = stage_tmp;
    }
    std::string pc_tmp;
    if (extract_json_string(rq.body, "passcode", pc_tmp) && !pc_tmp.empty())
      opts.passcode = pc_tmp;
    if (opts.passcode.size() != 32) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Passcode must be 32 characters\"}");
      return;
    }
    (void)extract_json_bool(rq.body, "auto_install", auto_install);
    (void)extract_json_bool(rq.body, "delete_after_install", delete_after_install);
    (void)extract_json_bool(rq.body, "auto_sign_elf", opts.auto_sign_elf);
    (void)extract_json_bool(rq.body, "auto_keystone", opts.auto_keystone);

    const auto pre = max::daemon::ps5_pkg::inspect_ps5_build_source(
        opts.source_dir, opts.output_path, opts.stage_dir);
    if (!pre.ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"" + json_escape(pre.error) + "\"}");
      return;
    }
    if (!pre.out_space_ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"Insufficient free space on output drive\"}");
      return;
    }
    if (pre.format == "archive" && !pre.temp_space_ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"Insufficient free space on /data for archive staging\"}");
      return;
    }

    FsTaskItem item{};
    item.from = opts.source_dir;
    item.to = opts.output_path;
    item.custom_fn = [opts, auto_install, delete_after_install](std::string &err) -> bool {
      std::atomic<bool> cancel_bridge{false};
      uint64_t prev_done = 0, last_total = 0;
      auto extract_adapter = [](const std::string &arch, const std::string &dst,
                                const std::string &pw, std::string &ex_err) {
        int ex_files = 0;
        http::ArchiveProgress prog{
            [](uint64_t tb, uint64_t ti) { fs_task_queue().set_totals(tb, ti); },
            [](uint64_t db, uint64_t di) { fs_task_queue().add_progress(db, di); },
            [](const std::string &f) { fs_task_queue().set_current_file(f); },
            []() { return fs_task_queue().is_cancelled(); },
        };
        return extract_archive_any({arch, dst, pw, false}, ex_files, ex_err,
                                   prog);
      };
      const auto res = max::daemon::ps5_pkg::build_ps5_fpkg_from_source(
          opts, extract_adapter,
          [&](const std::string &stage, uint64_t done, uint64_t total,
              const std::string &cur) {
            if (fs_task_queue().is_cancelled())
              cancel_bridge.store(true, std::memory_order_release);
            if (total > 0 && total != last_total) {
              fs_task_queue().set_totals(total, 1);
              last_total = total;
            }
            if (done > prev_done) {
              fs_task_queue().add_progress(done - prev_done, 0);
              prev_done = done;
            }
            fs_task_queue().set_current_file(
                cur.empty() ? stage : (stage + ": " + cur));
          },
          cancel_bridge);
      if (!res.ok) {
        err = res.error;
        return false;
      }
      fs_task_queue().add_progress(0, 1);
      if (auto_install) {
#if !defined(__ORBIS__) && !defined(PS4)
        fs_task_queue().set_current_file("Installing PKG on PS5...");
        max::daemon::PkgInstallRequest ireq{};
        ireq.path = opts.output_path;
        ireq.force = true;
        const auto ires = max::daemon::install_pkg(ireq);
        if (ires.status != max::daemon::PkgInstallStatus::Started) {
          err = ires.message.empty() ? "PKG built, but PS5 install failed" : ires.message;
          return false;
        }
        max::daemon::schedule_post_install_cleanup(ires, delete_after_install);
#else
        (void)delete_after_install;
        err = "Auto-install after PS5 FPKG build is PS5-only";
        return false;
#endif
      }
      return true;
    };
    int http_st = 500;
    std::string start_err;
    if (!fs_task_queue().start(FsTaskOp::Custom, true, {std::move(item)}, false,
                               http_st, start_err)) {
      send_json(rq.fd, http_st,
                "{\"ok\":false,\"message\":\"" + json_escape(start_err) + "\"}");
      return;
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"message\":\"PS5 FPKG build started\"}");
    return;
  });
  (void)api.register_route("POST", "/api/pkgs/verify", [](const HttpRequest &rq) {
    std::string pkg_path;
    if (!extract_json_string(rq.body, "path", pkg_path) ||
        !is_safe_abs_path(pkg_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid PKG path\"}");
      return;
    }
    std::string summary;
    const bool ok = max::daemon::ps5_pkg::verify_ps5_pkg_file(pkg_path, summary);
    send_json(rq.fd, ok ? 200 : 400,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"summary\":\"" + json_escape(summary) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/pkgs/extract", [](const HttpRequest &rq) {
    std::string pkg_path;
    std::string dest_dir;
    if (!extract_json_string(rq.body, "path", pkg_path) ||
        !extract_json_string(rq.body, "dest_dir", dest_dir) ||
        !is_safe_abs_path(pkg_path) || !is_safe_abs_path(dest_dir) ||
        is_protected_resolved_path(dest_dir)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid path or destination\"}");
      return;
    }
    uint32_t count = 0;
    std::string err;
    const bool ok = max::daemon::ps5_pkg::extract_ps5_pkg_metadata(
        pkg_path, dest_dir, count, err);
    send_json(rq.fd, ok ? 200 : 500,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"extracted\":" + std::to_string(count) +
                  ",\"message\":\"" + json_escape(ok ? ("Extracted " + std::to_string(count) + " sce_sys files") : err) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/backport/inspect", [](const HttpRequest &rq) {
    std::string dir_path;
    if (!extract_json_string(rq.body, "path", dir_path) ||
        !is_safe_abs_path(dir_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid game folder path\"}");
      return;
    }
    const auto info = max::daemon::backport::inspect_game_backport(dir_path);
    if (!info.ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"" + json_escape(info.error) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true";
    j += ",\"path\":\"" + json_escape(info.path) + "\"";
    j += ",\"title_id\":\"" + json_escape(info.title_id) + "\"";
    j += ",\"content_id\":\"" + json_escape(info.content_id) + "\"";
    j += ",\"param_req_fw\":\"" + json_escape(info.param_req_fw) + "\"";
    j += ",\"param_sdk_ver\":\"" + json_escape(info.param_sdk_ver) + "\"";
    j += std::string(",\"has_fakelib\":") + (info.has_fakelib ? "true" : "false");
    j += ",\"total_binaries\":" + std::to_string(info.total_binaries);
    j += ",\"patchable_binaries\":" + std::to_string(info.patchable_binaries);
    j += ",\"encrypted_binaries\":" + std::to_string(info.encrypted_binaries);
    j += ",\"max_ps5_sdk\":\"" + max::daemon::backport::format_sdk_hex(info.max_ps5_sdk) + "\"";
    j += ",\"max_ps4_sdk\":\"" + max::daemon::backport::format_sdk_hex(info.max_ps4_sdk) + "\"";
    j += ",\"eboot_format\":\"" + json_escape(info.eboot_format) + "\"}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("POST", "/api/backport/run", [](const HttpRequest &rq) {
    max::daemon::backport::BackportRunOptions opts{};
    if (!extract_json_string(rq.body, "path", opts.game_dir) ||
        !is_safe_abs_path(opts.game_dir) ||
        is_protected_resolved_path(opts.game_dir)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid or protected folder path\"}");
      return;
    }
    (void)extract_json_string(rq.body, "target_fw", opts.target_fw);
    if (opts.target_fw.empty())
      opts.target_fw = "auto";
    (void)extract_json_bool(rq.body, "backup", opts.create_backups);
    opts.host_fw_ver = detect_prospero_host_fw();
    const auto res = max::daemon::backport::backport_game_folder(opts);
    if (!res.ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"" + json_escape(res.error) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true";
    j += ",\"target_label\":\"" + json_escape(res.target_label) + "\"";
    j += ",\"target_ps5_sdk\":\"" + max::daemon::backport::format_sdk_hex(res.target_ps5_sdk) + "\"";
    j += ",\"binaries_scanned\":" + std::to_string(res.binaries_scanned);
    j += ",\"binaries_patched\":" + std::to_string(res.binaries_patched);
    j += ",\"binaries_skipped\":" + std::to_string(res.binaries_skipped);
    j += ",\"binaries_encrypted\":" + std::to_string(res.binaries_encrypted);
    j += std::string(",\"param_json_patched\":") + (res.param_json_patched ? "true" : "false");
    j += ",\"message\":\"Backported " + std::to_string(res.binaries_patched) +
         " binaries to FW " + json_escape(res.target_label) + "\"}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("POST", "/api/backport/restore", [](const HttpRequest &rq) {
    std::string dir_path;
    if (!extract_json_string(rq.body, "path", dir_path) ||
        !is_safe_abs_path(dir_path) ||
        is_protected_resolved_path(dir_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid or protected folder path\"}");
      return;
    }
    uint32_t restored = 0;
    std::string err;
    const bool ok = max::daemon::backport::restore_game_backport(
        dir_path, restored, err);
    send_json(rq.fd, ok ? 200 : 500,
              std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"restored\":" + std::to_string(restored) +
                  ",\"message\":\"" + json_escape(ok ? ("Restored " + std::to_string(restored) + " .bak file(s)") : err) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/backport/bps", [](const HttpRequest &rq) {
    std::string src_path, bps_path, out_path;
    if (!extract_json_string(rq.body, "src_path", src_path) ||
        !extract_json_string(rq.body, "bps_path", bps_path) ||
        !is_safe_abs_path(src_path) || !is_safe_abs_path(bps_path) ||
        is_protected_resolved_path(src_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid src_path or bps_path\"}");
      return;
    }
    (void)extract_json_string(rq.body, "out_path", out_path);
    if (out_path.empty())
      out_path = src_path;
    if (!is_safe_abs_path(out_path) || is_protected_resolved_path(out_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid out_path\"}");
      return;
    }
    auto rd_all = [](const std::string &p, std::vector<uint8_t> &v) -> bool {
      const int fd = ::open(p.c_str(), O_RDONLY);
      if (fd < 0) return false;
      struct stat st {};
      if (::fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > 256LL * 1024 * 1024) {
        ::close(fd); return false;
      }
      v.resize(static_cast<size_t>(st.st_size));
      size_t off = 0;
      while (off < v.size()) {
        const ssize_t n = ::read(fd, v.data() + off, v.size() - off);
        if (n <= 0) { ::close(fd); return false; }
        off += static_cast<size_t>(n);
      }
      ::close(fd);
      return true;
    };
    std::vector<uint8_t> src, patch, dst;
    if (!rd_all(src_path, src) || !rd_all(bps_path, patch)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Failed reading source or .bps file\"}");
      return;
    }
    std::string err;
    if (!max::daemon::backport::apply_bps_patch(src, patch, dst, err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    if (!max::daemon::atomic_write_file(out_path, dst.data(), dst.size())) {
      send_json(rq.fd, 500, "{\"ok\":false,\"message\":\"Failed writing patched output\"}");
      return;
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"bytes\":" + std::to_string(dst.size()) +
                  ",\"message\":\"BPS patch applied\"}");
    return;
  });
  (void)api.register_route("GET", "/api/backport/overlays", [](const HttpRequest &rq) {
    const auto list = max::daemon::backport_overlay::list_backport_overlays();
    std::string j = "{\"ok\":true,\"overlays\":[";
    for (size_t i = 0; i < list.size(); ++i) {
      if (i > 0) j += ",";
      const auto &o = list[i];
      j += "{\"title_id\":\"" + json_escape(o.title_id) + "\"";
      j += ",\"target_fw\":\"" + json_escape(o.target_fw) + "\"";
      j += ",\"source_path\":\"" + json_escape(o.source_path) + "\"";
      j += std::string(",\"enabled\":") + (o.enabled ? "true" : "false");
      j += std::string(",\"has_fakelib\":") + (o.has_fakelib ? "true" : "false");
      j += ",\"binaries_patched\":" + std::to_string(o.binaries_patched);
      j += ",\"total_bytes\":" + std::to_string(o.total_bytes) + "}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("POST", "/api/backport/overlay/create", [](const HttpRequest &rq) {
    max::daemon::backport_overlay::OverlayCreateOptions opts{};
    if (!extract_json_string(rq.body, "source_path", opts.source_path) ||
        !is_safe_abs_path(opts.source_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid source_path\"}");
      return;
    }
    (void)extract_json_string(rq.body, "title_id", opts.title_id);
    (void)extract_json_string(rq.body, "target_fw", opts.target_fw);
    if (opts.target_fw.empty())
      opts.target_fw = "auto";
    opts.host_fw_ver = detect_prospero_host_fw();
    const auto res = max::daemon::backport_overlay::create_backport_overlay(opts);
    if (!res.ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"" + json_escape(res.error) + "\"}");
      return;
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"title_id\":\"" + json_escape(res.entry.title_id) +
                  "\",\"binaries_patched\":" + std::to_string(res.entry.binaries_patched) +
                  ",\"message\":\"Micro-overlay ready for " + json_escape(res.entry.title_id) +
                  " (FW " + json_escape(res.entry.target_fw) + ")\"}");
    return;
  });
  (void)api.register_route("POST", "/api/backport/overlay/capture", [](const HttpRequest &rq) {
    std::string tid;
    std::string target_fw = "auto";
    if (!extract_json_string(rq.body, "title_id", tid)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Missing title_id\"}");
      return;
    }
    (void)extract_json_string(rq.body, "target_fw", target_fw);
    const auto res = max::daemon::backport_overlay::capture_mounted_backport_overlay(
        tid, target_fw, detect_prospero_host_fw());
    if (!res.ok) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"" + json_escape(res.error) + "\"}");
      return;
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"title_id\":\"" + json_escape(res.entry.title_id) +
                  "\",\"binaries_patched\":" + std::to_string(res.entry.binaries_patched) +
                  ",\"message\":\"Captured & backported " + json_escape(res.entry.title_id) +
                  " (FW " + json_escape(res.entry.target_fw) + ")\"}");
    return;
  });
  (void)api.register_route("POST", "/api/backport/overlay/toggle", [](const HttpRequest &rq) {
    std::string tid;
    bool en = true;
    if (!extract_json_string(rq.body, "title_id", tid)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Missing title_id\"}");
      return;
    }
    (void)extract_json_bool(rq.body, "enabled", en);
    const bool ok = max::daemon::backport_overlay::set_backport_overlay_enabled(tid, en);
    send_json(rq.fd, ok ? 200 : 404,
              ok ? "{\"ok\":true}" : "{\"ok\":false,\"message\":\"Overlay not found\"}");
    return;
  });
  (void)api.register_route("POST", "/api/backport/overlay/delete", [](const HttpRequest &rq) {
    std::string tid;
    if (!extract_json_string(rq.body, "title_id", tid)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Missing title_id\"}");
      return;
    }
    const bool ok = max::daemon::backport_overlay::delete_backport_overlay(tid);
    send_json(rq.fd, ok ? 200 : 400,
              ok ? "{\"ok\":true,\"message\":\"Overlay removed\"}" : "{\"ok\":false,\"message\":\"Invalid title_id\"}");
    return;
  });
  (void)api.register_route("POST", "/api/pkgs/install_dir", [](const HttpRequest &rq) {
    std::string dir_path;
    if (!extract_json_string(rq.body, "path", dir_path) ||
        !is_safe_abs_path(dir_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid folder path\"}");
      return;
    }
    std::string err;
    if (!max::daemon::install_app_title_dir(dir_path, err)) {
      send_json(rq.fd, 500,
                "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"message\":\"Game folder install started\"}");
    return;
  });
  (void)api.register_route("POST", "/api/pkgs/delete", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/dlqueue/add", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string urls_txt;
    if (!extract_json_string(body, "urls", urls_txt) || urls_txt.empty()) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing urls\"}");
      return;
    }
    bool auto_install = true;
    bool delete_after = false;
    int connections = 8;
    std::string dest_dir = kPkgStageDir;
    (void)extract_json_bool(body, "auto_install", auto_install);
    (void)extract_json_bool(body, "delete_after", delete_after);
    (void)extract_json_int(body, "connections", connections);
    if (connections < 1) connections = 1;
    if (connections > 16) connections = 16;
    if (extract_json_string(body, "dest_dir", dest_dir) &&
        !is_safe_abs_path(dest_dir)) {
      dest_dir = kPkgStageDir;
    }
    while (dest_dir.size() > 1 && dest_dir.back() == '/')
      dest_dir.pop_back();

    int added = 0;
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
      if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) {
        const size_t sl = u.find_last_of('/');
        std::string raw_nm = sl == std::string::npos ? "download.bin" : u.substr(sl + 1);
        const size_t qm = raw_nm.find('?');
        if (qm != std::string::npos) raw_nm.resize(qm);
        const std::string nm = sanitize_pkg_name(raw_nm.empty() ? "download.bin" : raw_nm);
        (void)dl_queue().enqueue(u, nm, dest_dir + "/" + nm,
                                 auto_install, delete_after,
                                 static_cast<uint8_t>(connections));
        ++added;
      }
      p = e + 1;
    }
    if (added == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"No valid http:// or https:// URLs found\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"added\":" + std::to_string(added) + "}");
    return;
  });
  (void)api.register_route("POST", "/api/dlqueue/pause", [](const HttpRequest &rq) {
    std::string id_s;
    if (!extract_json_string(rq.body, "id", id_s)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Missing id\"}");
      return;
    }
    const bool ok = dl_queue().pause(std::strtoull(id_s.c_str(), nullptr, 10));
    send_json(rq.fd, ok ? 200 : 404, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/dlqueue/resume", [](const HttpRequest &rq) {
    std::string id_s;
    if (!extract_json_string(rq.body, "id", id_s)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Missing id\"}");
      return;
    }
    const bool ok = dl_queue().resume(std::strtoull(id_s.c_str(), nullptr, 10));
    send_json(rq.fd, ok ? 200 : 404, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/dlqueue/pause_all", [](const HttpRequest &rq) {
    dl_queue().pause_all();
    send_json(rq.fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("POST", "/api/dlqueue/resume_all", [](const HttpRequest &rq) {
    dl_queue().resume_all();
    send_json(rq.fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("POST", "/api/dlqueue/remove", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string id_s;
    if (!extract_json_string(body, "id", id_s)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing id\"}");
      return;
    }
    const uint64_t tid_n = std::strtoull(id_s.c_str(), nullptr, 10);
    (void)dl_queue().remove(tid_n);
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("POST", "/api/pkgs/auto_rename", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
      const max::daemon::PkgContainerInfo meta =
          max::daemon::inspect_pkg_container(full);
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
  });
  (void)api.register_route("GET", "/api/dlqueue/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             const auto items = dl_queue().list();
                             std::string j = "{\"ok\":true,\"speed_limit_kbps\":" +
                                             std::to_string(dl_queue().speed_limit_kbps()) +
                                             ",\"items\":[";
                             for (size_t i = 0; i < items.size(); ++i) {
                               if (i > 0) j += ",";
                               const auto &it = items[i];
                               uint64_t cur_sz = it.bytes_done;
                               struct stat st {};
                               const std::string part_p = it.dest + ".part";
                               if (it.status == http::DlStatus::Done &&
                                   ::stat(it.dest.c_str(), &st) == 0 && st.st_size > 0)
                                 cur_sz = static_cast<uint64_t>(st.st_size);
                               else if (cur_sz == 0 &&
                                        it.status != http::DlStatus::Downloading &&
                                        ::stat(part_p.c_str(), &st) == 0 && st.st_size > 0)
                                 cur_sz = static_cast<uint64_t>(st.st_size);
                               j += "{\"id\":" + std::to_string(it.id) +
                                    ",\"name\":\"" + json_escape(it.name) +
                                    "\",\"url\":\"" + json_escape(it.url) +
                                    "\",\"dest\":\"" + json_escape(it.dest) +
                                    "\",\"status\":\"" + json_escape(dl_status_name(it.status)) +
                                    "\",\"error\":\"" + json_escape(it.error) +
                                    "\",\"bytes\":" + std::to_string(cur_sz) +
                                    ",\"total_bytes\":" + std::to_string(it.total_bytes) +
                                    ",\"speed_bps\":" + std::to_string(it.speed_bps) +
                                    ",\"connections\":" + std::to_string(it.connections) +
                                    ",\"auto_install\":" + (it.auto_install ? "true" : "false") + "}";
                             }
                             j += "]}";
                             send_json(fd, 200, j);
                             });
  (void)api.register_route("POST", "/api/dlqueue/clear", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             dl_queue().clear_finished();
                             send_json(fd, 200, "{\"ok\":true}");
                             });
  (void)api.register_route("POST", "/api/dlqueue/speed_limit", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
                             int kbps = 0;
                             (void)extract_json_int(rq.body, "kbps", kbps);
                             if (kbps < 0)
                               kbps = 0;
                             dl_queue().set_speed_limit_kbps(static_cast<uint32_t>(kbps));
                             max::daemon::gdrive::set_dlqueue_max_recv_speed_bps(
                                 static_cast<uint64_t>(kbps) * 1024ull);
                             send_json(fd, 200,
                                       "{\"ok\":true,\"speed_limit_kbps\":" +
                                           std::to_string(kbps) + "}");
                             });
  (void)api.register_route("GET", "/api/pkg/stream_next", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;

                             const std::string sid = query_param(query, "id");
                             std::shared_ptr<PkgStreamReq> req_obj;
                             const auto res = pkg_stream_mgr().poll_next(sid, 1500, req_obj);
                             if (res == PkgStreamManager::PollResult::NotFound) {
                               send_json(fd, 404, "{\"ok\":false,\"stopped\":true}");
                               return;
                             }
                             if (res == PkgStreamManager::PollResult::Stopped) {
                               send_json(fd, 200, "{\"ok\":false,\"stopped\":true}");
                               return;
                             }
                             if (res == PkgStreamManager::PollResult::Idle || !req_obj) {
                               send_json(fd, 200, "{\"ok\":true,\"idle\":true}");
                               return;
                             }
                             send_json(fd, 200,
                                       "{\"ok\":true,\"req_id\":" + std::to_string(req_obj->id) +
                                           ",\"offset\":" + std::to_string(req_obj->offset) +
                                           ",\"length\":" + std::to_string(req_obj->length) + "}");
                             });
  (void)api.register_route("POST", "/api/pkg/stream_stop", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;

                             pkg_stream_mgr().stop_session(query_param(query, "id"));
                             send_json(fd, 200, "{\"ok\":true}");
                             });
}

} // namespace max::daemon::remote_pkg_http::detail
