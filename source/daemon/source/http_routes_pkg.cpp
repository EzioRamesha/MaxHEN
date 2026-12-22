#include "http_routes_internal.hpp"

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
#include "ps5_image_reader.hpp"
#include "ps5_pkg_builder.hpp"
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
    std::thread([url, content_id, sz, force_reinstall, sess]() {
      usleep(120000);
      const bool ok =
          max::daemon::install_pkg({url, content_id, sz, force_reinstall}).status ==
          max::daemon::PkgInstallStatus::Started;
      if (!ok) {
        pkg_stream_mgr().stop_session(sess->id);
      }
    }).detach();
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
    if (ok && g_settings.snapshot().pkg_delete_after) {
      max::daemon::schedule_post_install_cleanup(inst_res, true);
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
    if (!is_safe_abs_path(dir_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid folder path\"}");
      return;
    }
    auto free_bytes_for = [](const std::string &p) -> uint64_t {
      std::string cur = p;
      while (!cur.empty()) {
        struct statvfs sv {};
        if (::statvfs(cur.c_str(), &sv) == 0)
          return static_cast<uint64_t>(sv.f_bavail) *
                 static_cast<uint64_t>(sv.f_frsize);
        const size_t sl = cur.find_last_of('/');
        if (sl == std::string::npos || sl == 0)
          break;
        cur.resize(sl);
      }
      struct statvfs sv {};
      if (::statvfs("/data", &sv) == 0)
        return static_cast<uint64_t>(sv.f_bavail) *
               static_cast<uint64_t>(sv.f_frsize);
      return 0;
    };
    const std::string out_q = query_param(rq.query, "out");
    const uint64_t out_free = free_bytes_for(out_q.empty() ? "/data/MaxHEN/pkgs" : out_q);
    const uint64_t tmp_free = free_bytes_for("/data/MaxHEN");

    struct stat st {};
    if (::stat(dir_path.c_str(), &st) != 0) {
      send_json(rq.fd, 404, "{\"ok\":false,\"message\":\"Source path not found\"}");
      return;
    }
    if (S_ISREG(st.st_mode)) {
      if (is_supported_archive_path(dir_path)) {
        const size_t sl = dir_path.find_last_of('/');
        const std::string fname =
            (sl == std::string::npos) ? dir_path : dir_path.substr(sl + 1);
        send_json(rq.fd, 200,
                  std::string("{\"ok\":true,\"format\":\"archive\",\"title\":\"") +
                      json_escape(fname) +
                      "\",\"title_id\":\"\",\"content_id\":\"\",\"version\":\"\"" +
                      ",\"has_icon\":false,\"eboot_status\":\"archive\"" +
                      ",\"has_keystone\":true,\"has_dds\":false" +
                      ",\"out_free_bytes\":" + std::to_string(out_free) +
                      ",\"temp_free_bytes\":" + std::to_string(tmp_free) +
                      ",\"bytes\":" + std::to_string(st.st_size) +
                      ",\"files\":1}");
        return;
      }
      const auto img = max::daemon::ps5_pkg::inspect_ps5_image(dir_path);
      if (!img.ok) {
        send_json(rq.fd, 400,
                  "{\"ok\":false,\"message\":\"" + json_escape(img.error) + "\"}");
        return;
      }
      send_json(rq.fd, 200,
                std::string("{\"ok\":true,\"format\":\"") +
                    max::daemon::ps5_pkg::ps5_image_format_name(img.format) +
                    "\",\"title\":\"" + json_escape(img.meta.title) +
                    "\",\"title_id\":\"" + json_escape(img.meta.title_id) +
                    "\",\"content_id\":\"" + json_escape(img.meta.content_id) +
                    "\",\"version\":\"" + json_escape(img.meta.version) +
                    "\",\"has_icon\":" + (img.has_icon ? "true" : "false") +
                    ",\"eboot_status\":\"image\",\"has_keystone\":true,\"has_dds\":false" +
                    ",\"out_free_bytes\":" + std::to_string(out_free) +
                    ",\"temp_free_bytes\":0" +
                    ",\"bytes\":" + std::to_string(img.image_size) +
                    ",\"files\":1}");
      return;
    }
    if (!S_ISDIR(st.st_mode)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Not a folder or image\"}");
      return;
    }
    max::daemon::SfoMetadata meta{};
    const std::string pj = dir_path + "/sce_sys/param.json";
    const std::string ps = dir_path + "/sce_sys/param.sfo";
    auto read_meta_file = [](const std::string &p, std::vector<uint8_t> &out) {
      const int fd = ::open(p.c_str(), O_RDONLY);
      if (fd < 0) return false;
      struct stat fst {};
      bool ok = false;
      if (::fstat(fd, &fst) == 0 && S_ISREG(fst.st_mode) && fst.st_size > 0 &&
          fst.st_size <= 512 * 1024) {
        out.resize(static_cast<size_t>(fst.st_size));
        ok = read_at(fd, 0, out.data(), out.size());
      }
      ::close(fd);
      return ok;
    };
    std::vector<uint8_t> buf;
    if (read_meta_file(pj, buf))
      meta = max::daemon::parse_param_json_bytes(buf.data(), buf.size());
    else if (read_meta_file(ps, buf))
      meta = max::daemon::parse_sfo_bytes(buf.data(), buf.size());
    if (!meta.valid) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"Missing or invalid sce_sys/param.json\"}");
      return;
    }
    std::string eboot_status = "missing";
    {
      const int efd = ::open((dir_path + "/eboot.bin").c_str(), O_RDONLY);
      if (efd >= 0) {
        uint8_t m[4]{};
        if (read_at(efd, 0, m, 4)) {
          const uint32_t v = static_cast<uint32_t>(m[0]) |
                             (static_cast<uint32_t>(m[1]) << 8) |
                             (static_cast<uint32_t>(m[2]) << 16) |
                             (static_cast<uint32_t>(m[3]) << 24);
          if (v == 0x464C457Fu)
            eboot_status = "raw_elf";
          else if (v == 0xEEF51454u || v == 0x1D3D154Fu)
            eboot_status = "fself";
          else
            eboot_status = "other";
        }
        ::close(efd);
      }
    }
    struct stat kst {};
    const bool has_keystone =
        (::stat((dir_path + "/sce_sys/keystone").c_str(), &kst) == 0 &&
         S_ISREG(kst.st_mode) && kst.st_size == 96);
    const bool has_dds =
        (::stat((dir_path + "/sce_sys/icon0.dds").c_str(), &kst) == 0 &&
         S_ISREG(kst.st_mode));
    const auto tinfo = max::daemon::resolve_entry_title_info(dir_path, true);
    uint64_t bytes = 0, files = 0;
    FsTaskQueue::scan_size_recursive(dir_path, bytes, files);
    send_json(rq.fd, 200,
              std::string("{\"ok\":true,\"title\":\"") + json_escape(meta.title) +
                  "\",\"title_id\":\"" + json_escape(meta.title_id) +
                  "\",\"content_id\":\"" + json_escape(meta.content_id) +
                  "\",\"version\":\"" + json_escape(meta.version) +
                  "\",\"has_icon\":" + (tinfo.has_icon ? "true" : "false") +
                  ",\"eboot_status\":\"" + eboot_status +
                  "\",\"has_keystone\":" + (has_keystone ? "true" : "false") +
                  ",\"has_dds\":" + (has_dds ? "true" : "false") +
                  ",\"out_free_bytes\":" + std::to_string(out_free) +
                  ",\"temp_free_bytes\":" + std::to_string(tmp_free) +
                  ",\"bytes\":" + std::to_string(bytes) +
                  ",\"files\":" + std::to_string(files) + "}");
    return;
  });
  (void)api.register_route("POST", "/api/pkgs/build", [](const HttpRequest &rq) {
    std::string source_dir, output_path, content_id, title_ov, version_ov;
    std::string archive_password;
    std::string passcode = "00000000000000000000000000000000";
    bool auto_install = false;
    bool delete_after_install = false;
    bool auto_sign_elf = true;
    bool auto_keystone = true;
    if (!extract_json_string(rq.body, "source_dir", source_dir) ||
        !extract_json_string(rq.body, "output_path", output_path) ||
        !is_safe_abs_path(source_dir) || !is_safe_abs_path(output_path) ||
        is_protected_resolved_path(output_path)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid source or output path\"}");
      return;
    }
    struct stat src_st {};
    if (::stat(source_dir.c_str(), &src_st) != 0) {
      send_json(rq.fd, 404, "{\"ok\":false,\"message\":\"Source not found\"}");
      return;
    }
    bool src_is_image = false;
    bool src_is_archive = false;
    uint64_t est_bytes = 0;
    if (S_ISREG(src_st.st_mode)) {
      if (max::daemon::ps5_pkg::detect_ps5_image_format(source_dir) !=
          max::daemon::ps5_pkg::Ps5ImageFormat::Unknown) {
        src_is_image = true;
        est_bytes = static_cast<uint64_t>(src_st.st_size);
      } else if (is_supported_archive_path(source_dir)) {
        src_is_archive = true;
        est_bytes = static_cast<uint64_t>(src_st.st_size);
      } else {
        send_json(rq.fd, 400,
                  "{\"ok\":false,\"message\":\"Unsupported file (expected .exfat, .ffpkg, .ffpfs, .ffpfsc, or archive)\"}");
        return;
      }
    } else if (S_ISDIR(src_st.st_mode)) {
      struct stat param_st {};
      const std::string param_path = source_dir + "/sce_sys/param.json";
      if (::stat(param_path.c_str(), &param_st) != 0 || !S_ISREG(param_st.st_mode)) {
        send_json(rq.fd, 400,
                  "{\"ok\":false,\"message\":\"Source folder must contain sce_sys/param.json\"}");
        return;
      }
      uint64_t fcnt = 0;
      FsTaskQueue::scan_size_recursive(source_dir, est_bytes, fcnt);
    } else {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid source type\"}");
      return;
    }
    (void)extract_json_string(rq.body, "content_id", content_id);
    (void)extract_json_string(rq.body, "title", title_ov);
    (void)extract_json_string(rq.body, "version", version_ov);
    (void)extract_json_string(rq.body, "archive_password", archive_password);
    std::string pc_tmp;
    if (extract_json_string(rq.body, "passcode", pc_tmp) && !pc_tmp.empty())
      passcode = pc_tmp;
    if (passcode.size() != 32) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Passcode must be 32 characters\"}");
      return;
    }
    (void)extract_json_bool(rq.body, "auto_install", auto_install);
    (void)extract_json_bool(rq.body, "delete_after_install", delete_after_install);
    (void)extract_json_bool(rq.body, "auto_sign_elf", auto_sign_elf);
    (void)extract_json_bool(rq.body, "auto_keystone", auto_keystone);

    // Pre-flight free space check on output directory (and /data/MaxHEN for archive staging).
    {
      auto check_free = [](const std::string &p) -> uint64_t {
        std::string cur = p;
        while (!cur.empty()) {
          struct statvfs sv {};
          if (::statvfs(cur.c_str(), &sv) == 0)
            return static_cast<uint64_t>(sv.f_bavail) *
                   static_cast<uint64_t>(sv.f_frsize);
          const size_t sl = cur.find_last_of('/');
          if (sl == std::string::npos || sl == 0)
            break;
          cur.resize(sl);
        }
        return UINT64_MAX;
      };
      const uint64_t out_free = check_free(output_path);
      if (out_free < 8ULL * 1024 * 1024 ||
          out_free - 8ULL * 1024 * 1024 < est_bytes) {
        send_json(rq.fd, 400,
                  "{\"ok\":false,\"message\":\"Insufficient free space on output drive\"}");
        return;
      }
      if (src_is_archive) {
        const uint64_t tmp_free = check_free("/data/MaxHEN");
        if (tmp_free < 16ULL * 1024 * 1024 ||
            tmp_free - 16ULL * 1024 * 1024 < est_bytes) {
          send_json(rq.fd, 400,
                    "{\"ok\":false,\"message\":\"Insufficient free space on /data for archive staging\"}");
          return;
        }
      }
    }

    FsTaskItem item{};
    item.from = source_dir;
    item.to = output_path;
    item.custom_fn = [source_dir, output_path, content_id, title_ov, version_ov,
                      archive_password, passcode, auto_install,
                      delete_after_install, auto_sign_elf, auto_keystone,
                      src_is_archive, est_bytes](std::string &err) -> bool {
      std::string effective_src = source_dir;
      std::string stage_dir;
      std::atomic<bool> cancel_bridge{false};
      const uint64_t unit_total = est_bytes > 0 ? est_bytes : 1ULL;
      const uint64_t weighted_total =
          src_is_archive ? (unit_total * 2ULL) : unit_total;
      fs_task_queue().set_totals(weighted_total, 1);
      uint64_t reported_done = 0;
      auto report_weighted = [&](uint64_t phase_base, uint64_t phase_span,
                                 uint64_t done, uint64_t total,
                                 const std::string &stage,
                                 const std::string &cur) {
        if (fs_task_queue().is_cancelled())
          cancel_bridge.store(true, std::memory_order_release);
        const uint64_t scaled =
            (total > 0)
                ? (phase_base +
                   std::min<uint64_t>(phase_span,
                                      (done * phase_span) / total))
                : phase_base;
        if (scaled > reported_done) {
          fs_task_queue().add_progress(scaled - reported_done, 0);
          reported_done = scaled;
        }
        fs_task_queue().set_current_file(
            cur.empty() ? stage : (stage + ": " + cur));
      };

      if (src_is_archive) {
        stage_dir = "/data/MaxHEN/tmp_pkg_build";
        (void)fs_task_queue().remove_recursive(stage_dir);
        fs_task_queue().set_current_file("Extracting archive...");
        int ex_files = 0;
        if (!extract_archive_any({source_dir, stage_dir, archive_password, false},
                                 ex_files, err, &fs_task_queue())) {
          (void)fs_task_queue().remove_recursive(stage_dir);
          return false;
        }
        reported_done = unit_total;
        // Locate game root folder or inner PS5 image up to 3 levels deep.
        auto has_param = [](const std::string &dir) {
          struct stat pst {};
          return ::stat((dir + "/sce_sys/param.json").c_str(), &pst) == 0 &&
                 S_ISREG(pst.st_mode);
        };
        std::function<std::string(const std::string &, int)> find_src =
            [&](const std::string &dir, int depth) -> std::string {
          if (has_param(dir))
            return dir;
          if (depth >= 3)
            return "";
          DIR *d = ::opendir(dir.c_str());
          if (!d)
            return "";
          std::string found;
          struct dirent *de = nullptr;
          while ((de = ::readdir(d)) != nullptr) {
            if (std::strcmp(de->d_name, ".") == 0 ||
                std::strcmp(de->d_name, "..") == 0)
              continue;
            const std::string sub = dir + "/" + de->d_name;
            struct stat sst {};
            if (::stat(sub.c_str(), &sst) != 0)
              continue;
            if (S_ISREG(sst.st_mode) &&
                max::daemon::ps5_pkg::detect_ps5_image_format(sub) !=
                    max::daemon::ps5_pkg::Ps5ImageFormat::Unknown) {
              found = sub;
              break;
            }
            if (S_ISDIR(sst.st_mode)) {
              found = find_src(sub, depth + 1);
              if (!found.empty())
                break;
            }
          }
          ::closedir(d);
          return found;
        };
        effective_src = find_src(stage_dir, 0);
        if (effective_src.empty()) {
          (void)fs_task_queue().remove_recursive(stage_dir);
          err = "Extracted archive does not contain sce_sys/param.json or a PS5 image";
          return false;
        }
      }
      max::daemon::ps5_pkg::Ps5PkgBuildOptions opts{};
      opts.source_dir = effective_src;
      opts.output_path = output_path;
      opts.content_id = content_id;
      opts.title_override = title_ov;
      opts.version_override = version_ov;
      opts.passcode = passcode;
      opts.auto_sign_elf = auto_sign_elf;
      opts.auto_keystone = auto_keystone;
      const uint64_t build_base = src_is_archive ? unit_total : 0ULL;
      const auto res = max::daemon::ps5_pkg::build_ps5_fpkg(
          opts,
          [&](const std::string &stage, uint64_t done, uint64_t total,
              const std::string &cur) {
            report_weighted(build_base, unit_total, done, total, stage, cur);
          },
          cancel_bridge);
      if (!stage_dir.empty())
        (void)fs_task_queue().remove_recursive(stage_dir);
      if (!res.ok) {
        err = res.error;
        return false;
      }
      if (weighted_total > reported_done)
        fs_task_queue().add_progress(weighted_total - reported_done, 1);
      else
        fs_task_queue().add_progress(0, 1);
      if (auto_install) {
        fs_task_queue().set_current_file("Installing PKG on PS5...");
        std::string ierr;
        if (!max::daemon::install_pkg_to_ps5(output_path, delete_after_install,
                                             ierr)) {
          err = ierr.empty() ? "PKG built, but PS5 install failed" : ierr;
          return false;
        }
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
    (void)extract_json_bool(body, "auto_install", auto_install);
    (void)extract_json_bool(body, "delete_after", delete_after);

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
      if (u.rfind("http://", 0) == 0) {
        const size_t sl = u.find_last_of('/');
        const std::string nm = sanitize_pkg_name(
            sl == std::string::npos ? "remote.pkg" : u.substr(sl + 1));
        (void)dl_queue().enqueue(u, nm, std::string(kPkgStageDir) + "/" + nm,
                                 auto_install, delete_after);
        ++added;
      }
      p = e + 1;
    }
    if (added == 0) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"No valid http:// URLs found\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"added\":" + std::to_string(added) + "}");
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
  });
  (void)api.register_route("GET", "/api/dlqueue/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             const auto items = dl_queue().list();
                             std::string j = "{\"ok\":true,\"items\":[";
                             for (size_t i = 0; i < items.size(); ++i) {
                               if (i > 0) j += ",";
                               const auto &it = items[i];
                               uint64_t cur_sz = 0;
                               struct stat st {};
                               if (::stat(it.dest.c_str(), &st) == 0 && st.st_size > 0)
                                 cur_sz = static_cast<uint64_t>(st.st_size);
                               j += "{\"id\":" + std::to_string(it.id) +
                                    ",\"name\":\"" + json_escape(it.name) +
                                    "\",\"url\":\"" + json_escape(it.url) +
                                    "\",\"status\":\"" + json_escape(dl_status_name(it.status)) +
                                    "\",\"error\":\"" + json_escape(it.error) +
                                    "\",\"bytes\":" + std::to_string(cur_sz) +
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
