#include "http_routes_internal.hpp"
#include "archive_manager.hpp"
#include "buffered_fd_writer.hpp"
#if defined(__ORBIS__) || defined(__PROSPERO__) || defined(__FreeBSD__)
extern "C" int unmount(const char *, int);
#endif
#include <sys/statvfs.h>

#include "daemon_gdrive.hpp"
#include "daemon_klog.hpp"
#include "daemon_mem_scan.hpp"
#include "daemon_ntfs.hpp"
#include "daemon_ops.hpp"
#include "daemon_pkg_installer.hpp"
#include "elfldr_remote.h"
#include "fs_store.hpp"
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
#include "storage_analyzer.hpp"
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

namespace {

struct UndoMoveEntry {
  std::vector<std::pair<std::string, std::string>> pairs;
  std::string label;
};

std::mutex g_fs_undo_mu;
std::vector<UndoMoveEntry> g_fs_undo_stack;

void record_fs_undo_moves(std::vector<std::pair<std::string, std::string>> pairs,
                          const std::string &label) {
  if (pairs.empty())
    return;
  std::lock_guard<std::mutex> lk(g_fs_undo_mu);
  if (g_fs_undo_stack.size() >= 16)
    g_fs_undo_stack.erase(g_fs_undo_stack.begin());
  g_fs_undo_stack.push_back(UndoMoveEntry{std::move(pairs), label});
}

bool peek_fs_undo_move(UndoMoveEntry &out) {
  std::lock_guard<std::mutex> lk(g_fs_undo_mu);
  if (g_fs_undo_stack.empty())
    return false;
  out = g_fs_undo_stack.back();
  return true;
}

bool pop_fs_undo_move(UndoMoveEntry &out) {
  std::lock_guard<std::mutex> lk(g_fs_undo_mu);
  if (g_fs_undo_stack.empty())
    return false;
  out = std::move(g_fs_undo_stack.back());
  g_fs_undo_stack.pop_back();
  return true;
}

} // namespace

void register_fs_routes(HttpRouter &api, HttpRouter &stream) {
  (void)api.register_route("GET", "/api/fs/stat_size", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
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
  });
  (void)api.register_route("GET", "/api/fs/list", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
    handle_fs_list(fd, query_param(query, "path"));
    return;
  });
  auto serve_fs_download = [](const HttpRequest &rq, bool head_only) {
    std::string range_hdr;
    size_t rp = rq.headers.find("\r\nRange:");
    if (rp == std::string_view::npos) rp = rq.headers.find("\r\nrange:");
    if (rp != std::string_view::npos) {
      size_t vs = rp + 8;
      while (vs < rq.headers.size() && rq.headers[vs] == ' ') ++vs;
      const size_t ve = rq.headers.find("\r\n", vs);
      if (ve != std::string_view::npos)
        range_hdr.assign(rq.headers.data() + vs, ve - vs);
    }
    handle_fs_download(rq.fd, query_param(rq.query, "path"),
                       query_param(rq.query, "inline") == "1", range_hdr,
                       head_only);
  };
  (void)api.register_route("GET", "/api/fs/download", [serve_fs_download](const HttpRequest &rq) {
    serve_fs_download(rq, false);
  });
  (void)api.register_route("HEAD", "/api/fs/download", [serve_fs_download](const HttpRequest &rq) {
    serve_fs_download(rq, true);
  });
  (void)api.register_route("GET", "/api/fs/read", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
    handle_fs_read(fd, query_param(query, "path"));
    return;
  });
  (void)api.register_route("GET", "/api/fs/info", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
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
      FsTaskQueue::scan_size_recursive(fpath, sz, files);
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
  });
  (void)api.register_route("POST", "/api/fs/upload_init", [](const HttpRequest &rq) {
    std::string dir = query_param(rq.query, "dir");
    const std::string rel = query_param(rq.query, "rel");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    if (!is_safe_abs_path(dir) || rel.empty() ||
        rel.find("..") != std::string::npos || rel.front() == '/') {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const uint64_t total =
        std::strtoull(query_param(rq.query, "total").c_str(), nullptr, 10);
    if (total > 0) {
      struct statvfs sv {};
      if (::statvfs(dir.c_str(), &sv) == 0) {
        const uint64_t avail =
            static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
        if (avail < total) {
          send_json(rq.fd, 507,
                    "{\"ok\":false,\"message\":\"Insufficient storage space on target drive\"}");
          return;
        }
      }
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + rel;
    const std::string part = dest + ".part";
    for (size_t i = dir.size() + 1; i < dest.size(); ++i) {
      if (dest[i] == '/')
        (void)::mkdir(dest.substr(0, i).c_str(), 0777);
    }
    const int ufd = ::open(part.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
    if (ufd < 0) {
      send_json(rq.fd, 500, "{\"ok\":false,\"message\":\"Failed to open staging file\"}");
      return;
    }
    ::close(ufd);
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/fs/upload_finish", [](const HttpRequest &rq) {
    std::string dir = query_param(rq.query, "dir");
    const std::string rel = query_param(rq.query, "rel");
    while (dir.size() > 1 && dir.back() == '/')
      dir.pop_back();
    if (!is_safe_abs_path(dir) || rel.empty() ||
        rel.find("..") != std::string::npos || rel.front() == '/') {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const std::string dest = (dir == "/" ? "/" : dir + "/") + rel;
    const std::string part = dest + ".part";
    const int ufd = ::open(part.c_str(), O_RDONLY);
    if (ufd >= 0) {
      (void)::fsync(ufd);
      ::close(ufd);
    }
    if (::rename(part.c_str(), dest.c_str()) != 0) {
      send_json(rq.fd, 500, "{\"ok\":false,\"message\":\"Finalize upload rename failed\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)stream.register_route("POST", "/api/fs/upload_chunk", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
  [[maybe_unused]] const size_t body_off = rq.body_off;
  [[maybe_unused]] const uint64_t content_len = rq.content_len;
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
    const std::string part = dest + ".part";
    for (size_t i = dir.size() + 1; i < dest.size(); ++i) {
      if (dest[i] == '/')
        (void)::mkdir(dest.substr(0, i).c_str(), 0777);
    }
    const int ufd = ::open(part.c_str(), O_RDWR | O_CREAT, 0666);
    if (ufd < 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to open staging file\"}");
      return;
    }
    const bool no_trunc = (query_param(query, "no_trunc") == "1");
    if (offset == 0 && !no_trunc && ::ftruncate(ufd, 0) != 0) {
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
    bool chunk_ok = true;
    {
      max::daemon::BufferedFdWriter writer(ufd);
      if (req.size() > body_off) {
        const size_t avail = std::min<size_t>(req.size() - body_off, content_len);
        chunk_ok = writer.write(req.data() + body_off, avail);
        got += avail;
      }
      std::vector<char> buf(kIoBufBytes);
      while (chunk_ok && got < content_len) {
        const size_t want = static_cast<size_t>(
            std::min<uint64_t>(buf.size(), content_len - got));
        const ssize_t n = recv(fd, buf.data(), want, 0);
        if (n <= 0) {
          if (n < 0 && errno == EINTR)
            continue;
          chunk_ok = false;
          break;
        }
        chunk_ok = writer.write(buf.data(), static_cast<size_t>(n));
        got += static_cast<uint64_t>(n);
      }
      if (!writer.flush())
        chunk_ok = false;
    }
    if (!chunk_ok) {
      ::close(ufd);
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Chunk stream failed\"}");
      return;
    }
    const bool no_fin = (query_param(query, "no_fin") == "1");
    const bool is_final_chunk = (!no_fin && total > 0 && offset + got >= total);
    if (is_final_chunk)
      (void)::fsync(ufd);
    if (::close(ufd) != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Close/flush failed\"}");
      return;
    }
    if (is_final_chunk && ::rename(part.c_str(), dest.c_str()) != 0) {
      send_json(fd, 500, "{\"ok\":false,\"message\":\"Finalize upload rename failed\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"written\":" + std::to_string(got) + "}");
    return;
  });
  (void)stream.register_route("POST", "/api/fs/upload", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view query = rq.query;
  [[maybe_unused]] const std::string &req = *rq.raw_req;
  [[maybe_unused]] const size_t body_off = rq.body_off;
  [[maybe_unused]] const uint64_t content_len = rq.content_len;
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
  });
  (void)api.register_route("POST", "/api/fs/write", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string fpath, content, expected_ver, eol;
    bool bom = false;
    if (!extract_json_string(body, "path", fpath) ||
        !extract_json_string(body, "content", content) ||
        !is_safe_abs_path(fpath) || is_protected_resolved_path(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path or payload\"}");
      return;
    }
    (void)extract_json_string(body, "expected_version", expected_ver);
    (void)extract_json_string(body, "eol", eol);
    (void)extract_json_bool(body, "bom", bom);

    std::string out;
    if (bom)
      out.append("\xEF\xBB\xBF", 3);
    if (eol == "CRLF") {
      out.reserve(out.size() + content.size() + 64);
      for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\n' && (i == 0 || content[i - 1] != '\r'))
          out.push_back('\r');
        out.push_back(content[i]);
      }
    } else {
      out += content;
    }
    const auto wr = max::daemon::fs_store::write_text_file_optimistic(
        fpath, out, expected_ver);
    if (wr.http_status == 409) {
      send_json(fd, 409,
                "{\"ok\":false,\"conflict\":true,\"message\":\"File was modified on disk\"}");
      return;
    }
    send_json(fd, wr.ok ? 200 : wr.http_status,
              wr.ok ? ("{\"ok\":true,\"version\":\"" + wr.etag + "\"}")
                    : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/fs/mkdir", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string dpath;
    if (!extract_json_string(body, "path", dpath) || !is_safe_abs_path(dpath) ||
        is_protected_resolved_path(dpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const bool ok = (::mkdir(dpath.c_str(), 0777) == 0);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/fs/batch", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
          ((op == "delete" || op == "move") && is_protected_resolved_path(from))) {
        cJSON_Delete(root);
        send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid source path\"}");
        return;
      }
      if (op != "delete") {
        if (!is_safe_abs_path(to) || is_protected_resolved_path(to) ||
            FsTaskQueue::is_same_or_subpath(from, to)) {
          cJSON_Delete(root);
          send_json(fd, 400,
                    "{\"ok\":false,\"message\":\"Invalid destination path\"}");
          return;
        }
        if (conflict == "ask" && FsTaskQueue::path_exists(to)) {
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

    std::vector<std::pair<std::string, std::string>> undo_pairs;
    if (op == "move" && conflict != "overwrite") {
      undo_pairs.reserve(items.size());
      for (const auto &it : items)
        undo_pairs.emplace_back(it.from, it.to);
    }
    int http_st = 500;
    std::string start_err;
    FsTaskOp task_op = FsTaskOp::None;
    if (!parse_fs_task_op(op, task_op) ||
        !fs_task_queue().start(task_op, conflict == "overwrite", std::move(items), false,
                               http_st, start_err)) {
      send_json(fd, http_st,
                "{\"ok\":false,\"message\":\"" + json_escape(start_err) + "\"}");
      return;
    }
    if (!undo_pairs.empty())
      record_fs_undo_moves(std::move(undo_pairs),
                           "Move " + std::to_string(undo_pairs.size()) + " item(s)");
    send_json(fd, 200, "{\"ok\":true}");
    return;
  });
  (void)api.register_route("POST", "/api/fs/rename", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string from, to;
    if (!extract_json_string(body, "from", from) ||
        !extract_json_string(body, "to", to) || !is_safe_abs_path(from) ||
        !is_safe_abs_path(to) || is_protected_resolved_path(from) ||
        is_protected_resolved_path(to) ||
        FsTaskQueue::is_same_or_subpath(from, to)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    bool overwrite = true;
    (void)extract_json_bool(body, "overwrite", overwrite);
    if (!overwrite && FsTaskQueue::path_exists(to)) {
      send_json(fd, 409,
                "{\"ok\":false,\"exists\":true,\"message\":\"Destination exists\"}");
      return;
    }
    std::string bak;
    if (overwrite && FsTaskQueue::path_exists(to) && from != to) {
      bak = to + ".maxbak";
      (void)fs_task_queue().remove_recursive(bak);
      if (::rename(to.c_str(), bak.c_str()) != 0) {
        send_json(fd, 500, "{\"ok\":false,\"message\":\"Failed to stage destination\"}");
        return;
      }
    }
    bool ok = (::rename(from.c_str(), to.c_str()) == 0);
    if (!ok && errno == EXDEV) {
      ok = fs_task_queue().copy_recursive(from, to, overwrite) && fs_task_queue().remove_recursive(from);
    }
    if (ok) {
      if (!bak.empty()) {
        (void)fs_task_queue().remove_recursive(bak);
      } else if (from != to) {
        const size_t sl = to.find_last_of('/');
        const std::string lbl =
            "Rename to " + (sl == std::string::npos ? to : to.substr(sl + 1));
        record_fs_undo_moves({{from, to}}, lbl);
      }
    } else if (!bak.empty()) {
      (void)fs_task_queue().remove_recursive(to);
      (void)::rename(bak.c_str(), to.c_str());
    }
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/fs/undo", [](const HttpRequest &rq) {
    if (fs_task_queue().snapshot().active) {
      send_json(rq.fd, 409,
                "{\"ok\":false,\"message\":\"Transfer in progress — wait before undoing\"}");
      return;
    }
    UndoMoveEntry entry;
    if (!peek_fs_undo_move(entry)) {
      send_json(rq.fd, 404, "{\"ok\":false,\"message\":\"Nothing to undo\"}");
      return;
    }
    for (auto it = entry.pairs.rbegin(); it != entry.pairs.rend(); ++it) {
      const std::string &orig_from = it->first;
      const std::string &orig_to = it->second;
      if (!is_safe_abs_path(orig_from) || !is_safe_abs_path(orig_to) ||
          is_protected_resolved_path(orig_from) ||
          is_protected_resolved_path(orig_to)) {
        send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid undo path\"}");
        return;
      }
      if (!FsTaskQueue::path_exists(orig_to)) {
        send_json(rq.fd, 404,
                  "{\"ok\":false,\"message\":\"Cannot undo: moved item no longer exists\"}");
        return;
      }
      if (FsTaskQueue::path_exists(orig_from)) {
        send_json(rq.fd, 409,
                  "{\"ok\":false,\"message\":\"Cannot undo: original path already exists\"}");
        return;
      }
    }
    if (!pop_fs_undo_move(entry)) {
      send_json(rq.fd, 404, "{\"ok\":false,\"message\":\"Nothing to undo\"}");
      return;
    }
    size_t undone = 0;
    for (auto it = entry.pairs.rbegin(); it != entry.pairs.rend(); ++it) {
      const std::string &orig_from = it->first;
      const std::string &orig_to = it->second;
      bool ok = (::rename(orig_to.c_str(), orig_from.c_str()) == 0);
      if (!ok && errno == EXDEV) {
        if (fs_task_queue().copy_recursive(orig_to, orig_from, false)) {
          ok = fs_task_queue().remove_recursive(orig_to);
        } else {
          (void)fs_task_queue().remove_recursive(orig_from);
        }
      }
      if (!ok) {
        std::vector<std::pair<std::string, std::string>> remaining(
            entry.pairs.begin(), it.base());
        if (!remaining.empty())
          record_fs_undo_moves(std::move(remaining), entry.label);
        send_json(rq.fd, 500,
                  "{\"ok\":false,\"message\":\"Undo move failed\"}");
        return;
      }
      ++undone;
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"count\":" + std::to_string(undone) +
                  ",\"label\":\"" + json_escape(entry.label) + "\"}");
    return;
  });
  (void)api.register_route("POST", "/api/fs/copy", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string from, to;
    if (!extract_json_string(body, "from", from) ||
        !extract_json_string(body, "to", to) || !is_safe_abs_path(from) ||
        !is_safe_abs_path(to) || is_protected_resolved_path(to) ||
        FsTaskQueue::is_same_or_subpath(from, to)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    bool overwrite = true;
    (void)extract_json_bool(body, "overwrite", overwrite);
    if (!overwrite && FsTaskQueue::path_exists(to)) {
      send_json(fd, 409,
                "{\"ok\":false,\"exists\":true,\"message\":\"Destination exists\"}");
      return;
    }
    {
      struct stat fst {};
      if (::stat(from.c_str(), &fst) == 0 && S_ISREG(fst.st_mode)) {
        const size_t sl = to.find_last_of('/');
        const std::string pdir = (sl == std::string::npos || sl == 0) ? "/" : to.substr(0, sl);
        struct statvfs sv {};
        if (::statvfs(pdir.c_str(), &sv) == 0) {
          const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
          if (avail < static_cast<uint64_t>(fst.st_size)) {
            send_json(fd, 507, "{\"ok\":false,\"message\":\"Insufficient free disk space at destination\"}");
            return;
          }
        }
      }
    }
    const bool ok = fs_task_queue().copy_recursive(from, to, overwrite);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("POST", "/api/fs/delete", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string fpath;
    if (!extract_json_string(body, "path", fpath) ||
        !is_safe_abs_path(fpath) || is_protected_resolved_path(fpath)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Refused protected path\"}");
      return;
    }
    const bool ok = fs_task_queue().remove_recursive(fpath);
    send_json(fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  auto handle_extract_req = [](const HttpRequest &rq) {
    const int fd = rq.fd;
    const std::string &body = rq.body;
    std::string zpath, dest, password;
    bool delete_after = false;
    if (!extract_json_string(body, "path", zpath) ||
        !extract_json_string(body, "dest", dest) ||
        !is_safe_abs_path(zpath) || !is_safe_abs_path(dest) ||
        is_protected_resolved_path(dest)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid or protected path\"}");
      return;
    }
    {
      struct stat ast {};
      if (::stat(zpath.c_str(), &ast) == 0 && S_ISREG(ast.st_mode)) {
        std::string chk = dest;
        struct statvfs sv {};
        while (!chk.empty()) {
          if (::statvfs(chk.c_str(), &sv) == 0) {
            const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
            if (avail < static_cast<uint64_t>(ast.st_size)) {
              send_json(fd, 507, "{\"ok\":false,\"message\":\"Insufficient free space for extraction\"}");
              return;
            }
            break;
          }
          const size_t sl = chk.find_last_of('/');
          if (sl == std::string::npos) break;
          chk = (sl == 0) ? "/" : chk.substr(0, sl);
          if (chk == "/") {
            if (::statvfs("/", &sv) == 0) {
              const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
              if (avail < static_cast<uint64_t>(ast.st_size)) {
                send_json(fd, 507, "{\"ok\":false,\"message\":\"Insufficient free space for extraction\"}");
                return;
              }
            }
            break;
          }
        }
      }
    }
    (void)extract_json_string(body, "password", password);
    (void)extract_json_bool(body, "delete_after", delete_after);
    int st_code = 200;
    std::string err;
    FsTaskItem item{zpath, dest, password, delete_after, 0};
    if (!fs_task_queue().start(FsTaskOp::Unzip, true, {std::move(item)}, false,
                               st_code, err)) {
      send_json(fd, st_code,
                "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
  };
  (void)api.register_route("POST", "/api/fs/unzip", handle_extract_req);
  (void)api.register_route("POST", "/api/fs/extract", handle_extract_req);

  auto handle_compress_req = [](const HttpRequest &rq) {
    const int fd = rq.fd;
    const std::string &body = rq.body;
    std::string spath, dzip;
    uint64_t split_bytes = 0;
    if (!extract_json_string(body, "path", spath) ||
        !extract_json_string(body, "dest", dzip) ||
        !is_safe_abs_path(spath) || !is_safe_abs_path(dzip) ||
        is_protected_resolved_path(dzip)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Invalid or protected path\"}");
      return;
    }
    (void)extract_json_u64(body, "split_bytes", split_bytes);
    int st_code = 200;
    std::string err;
    FsTaskItem item{spath, dzip, {}, false, split_bytes};
    if (!fs_task_queue().start(FsTaskOp::Zip, true, {std::move(item)}, false,
                               st_code, err)) {
      send_json(fd, st_code,
                "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"async\":true}");
  };
  (void)api.register_route("POST", "/api/fs/zip", handle_compress_req);
  (void)api.register_route("POST", "/api/fs/compress", handle_compress_req);
  (void)api.register_route("POST", "/api/fs/backup_saves", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
    if (!fs_task_queue().start(FsTaskOp::Copy, true, std::move(items), false, st_code, err)) {
      send_json(fd, st_code, "{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(fd, 200, "{\"ok\":true,\"dest\":\"" + json_escape(dest_root) + "\"}");
    return;
  });
  (void)api.register_route("GET", "/api/fs/hex", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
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
  });
  (void)api.register_route("GET", "/api/fs/search", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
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
  });
  (void)api.register_route("GET", "/api/storage/analyze", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
    std::string j = "{\"ok\":true,\"mounts\":[";
    const auto mounts = storage_analyzer::collect_mounts();
    for (size_t i = 0; i < mounts.size(); ++i) {
      if (i > 0) j += ",";
      j += "{\"path\":\"" + json_escape(mounts[i].path) + "\",\"total_mb\":" +
           std::to_string(mounts[i].total_mb) + ",\"free_mb\":" + std::to_string(mounts[i].free_mb) + "}";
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
  });
  (void)api.register_route("GET", "/api/storage/tree", [](const HttpRequest &rq) {
    std::string target = query_param(rq.query, "path");
    if (target.empty()) target = "/user";
    size_t limit = 60;
    const std::string lim_s = query_param(rq.query, "limit");
    if (!lim_s.empty()) {
      const int v = std::atoi(lim_s.c_str());
      if (v > 0 && v <= 250) limit = static_cast<size_t>(v);
    }
    const auto tr = storage_analyzer::analyze_tree(target, limit);
    if (!tr.ok) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"" + json_escape(tr.error) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"root\":\"" + json_escape(tr.root) +
                    "\",\"total_bytes\":" + std::to_string(tr.total_bytes) +
                    ",\"total_files\":" + std::to_string(tr.total_files) +
                    ",\"total_dirs\":" + std::to_string(tr.total_dirs) +
                    ",\"children\":[";
    for (size_t i = 0; i < tr.children.size(); ++i) {
      if (i > 0) j += ",";
      const auto &c = tr.children[i];
      j += "{\"name\":\"" + json_escape(c.name) +
           "\",\"path\":\"" + json_escape(c.path) +
           "\",\"is_dir\":" + std::string(c.is_dir ? "true" : "false") +
           ",\"bytes\":" + std::to_string(c.bytes) +
           ",\"files\":" + std::to_string(c.files) +
           ",\"dirs\":" + std::to_string(c.dirs) + "}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("GET", "/api/storage/games", [](const HttpRequest &rq) {
    const auto games = storage_analyzer::analyze_games();
    std::string j = "{\"ok\":true,\"games\":[";
    for (size_t i = 0; i < games.size(); ++i) {
      if (i > 0) j += ",";
      const auto &g = games[i];
      j += "{\"title_id\":\"" + json_escape(g.title_id) +
           "\",\"name\":\"" + json_escape(g.name) +
           "\",\"icon_path\":\"" + json_escape(g.icon_path) +
           "\",\"total_bytes\":" + std::to_string(g.total_bytes) +
           ",\"last_saved\":" + std::to_string(g.last_saved) +
           ",\"parts\":[";
      for (size_t p = 0; p < g.parts.size(); ++p) {
        if (p > 0) j += ",";
        const auto &pt = g.parts[p];
        j += "{\"category\":\"" + json_escape(pt.category) +
             "\",\"path\":\"" + json_escape(pt.path) +
             "\",\"bytes\":" + std::to_string(pt.bytes) +
             ",\"files\":" + std::to_string(pt.files) + "}";
      }
      j += "]}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("GET", "/api/storage/scan_cleanup", [](const HttpRequest &rq) {
    const auto items = storage_analyzer::scan_cleanup();
    uint64_t safe_bytes = 0, review_bytes = 0;
    std::string j = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
      if (i > 0) j += ",";
      const auto &it = items[i];
      if (it.tier == "safe") safe_bytes += it.bytes;
      else review_bytes += it.bytes;
      j += "{\"path\":\"" + json_escape(it.path) +
           "\",\"category\":\"" + json_escape(it.category) +
           "\",\"tier\":\"" + json_escape(it.tier) +
           "\",\"reason\":\"" + json_escape(it.reason) +
           "\",\"title_id\":\"" + json_escape(it.title_id) +
           "\",\"bytes\":" + std::to_string(it.bytes) +
           ",\"is_dir\":" + std::string(it.is_dir ? "true" : "false") +
           ",\"protected\":" + std::string(it.protected_item ? "true" : "false") + "}";
    }
    j += "],\"safe_bytes\":" + std::to_string(safe_bytes) +
         ",\"review_bytes\":" + std::to_string(review_bytes) + "}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("POST", "/api/storage/clean_selected", [](const HttpRequest &rq) {
    std::vector<std::string> paths;
    bool dry_run = true;
    cJSON *root = cJSON_Parse(rq.body.c_str());
    if (root) {
      cJSON *dr = cJSON_GetObjectItem(root, "dry_run");
      if (dr && cJSON_IsBool(dr)) dry_run = cJSON_IsTrue(dr);
      cJSON *arr = cJSON_GetObjectItem(root, "paths");
      if (arr && cJSON_IsArray(arr)) {
        cJSON *el = nullptr;
        cJSON_ArrayForEach(el, arr) {
          if (cJSON_IsString(el) && el->valuestring) paths.emplace_back(el->valuestring);
        }
      }
      cJSON_Delete(root);
    }
    const auto res = storage_analyzer::clean_selected(paths, dry_run);
    std::string j = "{\"ok\":true,\"dry_run\":" + std::string(res.dry_run ? "true" : "false") +
                    ",\"removed\":" + std::to_string(res.removed) +
                    ",\"skipped\":" + std::to_string(res.skipped) +
                    ",\"freed_bytes\":" + std::to_string(res.freed_bytes) +
                    ",\"freed_mb\":" + std::to_string(res.freed_bytes / (1024ULL * 1024ULL)) +
                    ",\"removed_paths\":[";
    for (size_t i = 0; i < res.removed_paths.size(); ++i) {
      if (i > 0) j += ",";
      j += "\"" + json_escape(res.removed_paths[i]) + "\"";
    }
    j += "],\"skipped_paths\":[";
    for (size_t i = 0; i < res.skipped_paths.size(); ++i) {
      if (i > 0) j += ",";
      j += "\"" + json_escape(res.skipped_paths[i]) + "\"";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
    return;
  });
  (void)api.register_route("POST", "/api/storage/clean_orphans", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("POST", "/api/storage/bench", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
      if (!FsTaskQueue::write_all_fd(wfd, blk.data(), n)) { wok = false; break; }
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
  });
  (void)api.register_route("POST", "/api/ntfs/rescan", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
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
  });
  (void)api.register_route("GET", "/api/ntfs/stream", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string_view query = rq.query;
  [[maybe_unused]] const std::string_view hdr_view = rq.headers;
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
  });
  (void)api.register_route("POST", "/api/ntfs/install", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/ntfs/copy", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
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
        (void)fs_task_queue().remove_recursive(src);
    } else {
      err = "One side must be NTFS (ntfs0:/...) and the other internal/external (/data or /mnt/usb0)";
    }
    send_json(fd, ok ? 200 : 500,
              ok ? "{\"ok\":true}" : ("{\"ok\":false,\"message\":\"" + json_escape(err) + "\"}"));
    return;
  });
  (void)api.register_route("POST", "/api/ntfs/delete", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string_view path = rq.path;
  [[maybe_unused]] const std::string &body = rq.body;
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
  });
  (void)api.register_route("POST", "/api/ntfs/eject", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;
  [[maybe_unused]] const std::string &body = rq.body;
    std::string vol;
    if (!extract_json_string(body, "vol", vol)) {
      send_json(fd, 400, "{\"ok\":false,\"message\":\"Missing vol\"}");
      return;
    }
    const bool ok = max::daemon::ntfs_mgr::eject_volume(vol);
    send_json(fd, ok ? 200 : 404, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    return;
  });
  (void)api.register_route("GET", "/api/fs/task", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             const FsTaskSnapshot snap = fs_task_queue().snapshot();
                             std::string json =
                                 "{\"ok\":" + std::string(snap.ok ? "true" : "false") +
                                 ",\"active\":" + (snap.active ? "true" : "false") +
                                 ",\"op\":\"" + json_escape(fs_task_op_name(snap.op)) +
                                 "\",\"done_bytes\":" + std::to_string(snap.done_bytes) +
                                 ",\"total_bytes\":" + std::to_string(snap.total_bytes) +
                                 ",\"done_files\":" + std::to_string(snap.done_files) +
                                 ",\"total_files\":" + std::to_string(snap.total_files) +
                                 ",\"speed_bps\":" + std::to_string(snap.speed_bps) +
                                 ",\"eta_sec\":" + std::to_string(snap.eta_sec) +
                                 ",\"elapsed_sec\":" + std::to_string(snap.elapsed_sec) +
                                 ",\"completion_id\":" + std::to_string(snap.completion_id) +
                                 ",\"current_file\":\"" + json_escape(snap.current_file) +
                                 "\",\"error\":\"" + json_escape(snap.error) + "\"}";
                             send_json(fd, 200, json);
                             });
  (void)api.register_route("POST", "/api/fs/task/cancel", [](const HttpRequest &rq) {
  [[maybe_unused]] const int fd = rq.fd;

                             fs_task_queue().cancel();
                             send_json(fd, 200, "{\"ok\":true}");
                             });
  (void)api.register_route("GET", "/api/fs/upload_probe", [](const HttpRequest &rq) {
    const std::string dir = query_param(rq.query, "dir");
    const std::string name = sanitize_file_name(query_param(rq.query, "name"));
    if (!is_safe_abs_path(dir) || name.empty()) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid path\"}");
      return;
    }
    const std::string part = (dir == "/" ? "/" : dir + "/") + name + ".part";
    struct stat st {};
    if (::stat(part.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
      send_json(rq.fd, 200, "{\"ok\":true,\"exists\":false,\"size\":0,\"head_hash\":\"\"}");
      return;
    }
    std::string head_hash;
    const int pfd = ::open(part.c_str(), O_RDONLY);
    if (pfd >= 0) {
      const size_t n = std::min<size_t>(static_cast<size_t>(st.st_size), 65536u);
      std::vector<uint8_t> hb(n);
      if (n == 0 || read_at(pfd, 0, hb.data(), n)) {
        uint64_t h = 14695981039346656037ULL;
        for (uint8_t b : hb) {
          h ^= b;
          h *= 1099511628211ULL;
        }
        char buf[20]{};
        std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
        head_hash = buf;
      }
      ::close(pfd);
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"exists\":true,\"size\":" +
                  std::to_string(static_cast<uint64_t>(st.st_size)) +
                  ",\"head_hash\":\"" + head_hash + "\"}");
  });
  (void)api.register_route("GET", "/api/fs/folder_size", [](const HttpRequest &rq) {
    const std::string dir = query_param(rq.query, "path");
    struct stat root_st {};
    if (!is_safe_abs_path(dir) || ::lstat(dir.c_str(), &root_st) != 0 ||
        !S_ISDIR(root_st.st_mode)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Not a directory\"}");
      return;
    }
    uint64_t bytes = 0, files = 0, dirs = 0;
    std::vector<std::string> stack{dir};
    while (!stack.empty()) {
      const std::string cur = std::move(stack.back());
      stack.pop_back();
      DIR *d = ::opendir(cur.c_str());
      if (!d)
        continue;
      struct dirent *de = nullptr;
      while ((de = ::readdir(d)) != nullptr) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
          continue;
        const std::string full = (cur == "/" ? "/" : cur + "/") + de->d_name;
        struct stat st {};
        if (::lstat(full.c_str(), &st) != 0)
          continue;
        if (S_ISDIR(st.st_mode)) {
          ++dirs;
          stack.push_back(full);
        } else if (S_ISREG(st.st_mode)) {
          ++files;
          bytes += static_cast<uint64_t>(st.st_size);
        }
      }
      ::closedir(d);
    }
    send_json(rq.fd, 200,
              "{\"ok\":true,\"bytes\":" + std::to_string(bytes) +
                  ",\"files\":" + std::to_string(files) +
                  ",\"dirs\":" + std::to_string(dirs) + "}");
  });
  (void)api.register_route("POST", "/api/fs/chmod", [](const HttpRequest &rq) {
    std::string fpath, mode_str;
    bool recursive = false;
    if (!extract_json_string(rq.body, "path", fpath) ||
        !extract_json_string(rq.body, "mode", mode_str) ||
        !is_safe_abs_path(fpath) || is_protected_resolved_path(fpath)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid path or mode\"}");
      return;
    }
    (void)extract_json_bool(rq.body, "recursive", recursive);
    char *endp = nullptr;
    const unsigned long m = std::strtoul(mode_str.c_str(), &endp, 8);
    if (!endp || *endp != '\0' || m > 07777ul) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"Invalid octal mode\"}");
      return;
    }
    const mode_t mode = static_cast<mode_t>(m);
    if (!recursive) {
      const bool ok = (::chmod(fpath.c_str(), mode) == 0);
      send_json(rq.fd, ok ? 200 : 500, ok ? "{\"ok\":true}" : "{\"ok\":false}");
      return;
    }
    FsTaskItem item;
    item.from = fpath;
    item.custom_fn = [fpath, mode](std::string &err) -> bool {
      std::vector<std::string> stack{fpath};
      while (!stack.empty()) {
        if (fs_task_queue().is_cancelled()) {
          err = "Cancelled";
          return false;
        }
        const std::string cur = std::move(stack.back());
        stack.pop_back();
        struct stat st {};
        if (::lstat(cur.c_str(), &st) != 0 || S_ISLNK(st.st_mode))
          continue;
        (void)::chmod(cur.c_str(), mode);
        fs_task_queue().add_progress(0, 1);
        if (S_ISDIR(st.st_mode)) {
          DIR *d = ::opendir(cur.c_str());
          if (!d)
            continue;
          struct dirent *de = nullptr;
          while ((de = ::readdir(d)) != nullptr) {
            if (std::strcmp(de->d_name, ".") == 0 ||
                std::strcmp(de->d_name, "..") == 0)
              continue;
            stack.push_back((cur == "/" ? "/" : cur + "/") + de->d_name);
          }
          ::closedir(d);
        }
      }
      return true;
    };
    int st_code = 200;
    std::string q_err;
    const bool ok = fs_task_queue().start(FsTaskOp::Custom, true, {std::move(item)},
                                          false, st_code, q_err);
    send_json(rq.fd, ok ? 200 : st_code,
              ok ? "{\"ok\":true,\"async\":true}"
                 : ("{\"ok\":false,\"message\":\"" + json_escape(q_err) + "\"}"));
  });
  (void)api.register_route("POST", "/api/fs/download_tar", [](const HttpRequest &rq) {
    cJSON *root = cJSON_Parse(rq.body.c_str());
    const cJSON *arr = root ? cJSON_GetObjectItemCaseSensitive(root, "paths") : nullptr;
    std::vector<std::string> roots;
    if (cJSON_IsArray(arr)) {
      const cJSON *el = nullptr;
      cJSON_ArrayForEach(el, arr) {
        if (cJSON_IsString(el) && el->valuestring &&
            is_safe_abs_path(el->valuestring))
          roots.emplace_back(el->valuestring);
      }
    }
    if (root)
      cJSON_Delete(root);
    if (roots.empty()) {
      send_json(rq.fd, 400, "{\"ok\":false,\"message\":\"No valid paths\"}");
      return;
    }
    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/x-tar\r\n"
        "Content-Disposition: attachment; filename=\"maxhen_bundle.tar\"\r\n"
        "Connection: close\r\n\r\n";
    if (!FsTaskQueue::write_all_fd(rq.fd, hdr, std::strlen(hdr)))
      return;
    (void)http::stream_tar_to_fd(roots, rq.fd);
  });

  (void)api.register_route("POST", "/api/fs/usb_eject", [](const HttpRequest &rq) {
    std::string mount;
    (void)extract_json_string(rq.body, "path", mount);
    while (mount.size() > 1 && mount.back() == '/')
      mount.pop_back();
    const bool valid_usb =
        (mount.rfind("/mnt/usb", 0) == 0 && mount.size() == 9 &&
         mount[8] >= '0' && mount[8] <= '7') ||
        (mount.rfind("/mnt/ext", 0) == 0 && mount.size() == 9 &&
         (mount[8] == '0' || mount[8] == '1'));
    if (!valid_usb) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"message\":\"Path must be /mnt/usb0..7 or /mnt/ext0..1\"}");
      return;
    }
    for (const auto &it : dl_queue().list()) {
      if ((it.status == http::DlStatus::Downloading ||
           it.status == http::DlStatus::Installing) &&
          it.dest.rfind(mount, 0) == 0) {
        send_json(rq.fd, 409,
                  "{\"ok\":false,\"message\":\"Active download or install is using this USB drive\"}");
        return;
      }
    }
    ::sync();
#if defined(__ORBIS__) || defined(__PROSPERO__) || defined(__FreeBSD__)
    int rc = ::unmount(mount.c_str(), 0);
    if (rc != 0)
      rc = ::unmount(mount.c_str(), 0x80000 /* MNT_FORCE */);
    if (rc != 0) {
      send_json(rq.fd, 500,
                "{\"ok\":false,\"message\":\"USB unmount failed: " +
                    json_escape(std::strerror(errno)) + "\"}");
      return;
    }
#endif
    send_json(rq.fd, 200,
              "{\"ok\":true,\"message\":\"Safely ejected " +
                  json_escape(mount) + "\"}");
  });
}

} // namespace max::daemon::remote_pkg_http::detail
