#include "http_routes_internal.hpp"

#include "daemon_compressor.hpp"
#include "http_codec.hpp"

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_int;
using http::extract_json_string;
using http::is_safe_abs_path;
using http::json_escape;
using http::query_param;

void register_compressor_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/compressor/status",
                           [](const HttpRequest &rq) {
    const auto st = compressor::status();
    std::string j = "{\"ok\":true,\"active\":" +
                    std::string(st.active ? "true" : "false") +
                    ",\"mode\":\"" + json_escape(st.mode) +
                    "\",\"source_path\":\"" + json_escape(st.source_path) +
                    "\",\"dest_path\":\"" + json_escape(st.dest_path) +
                    "\",\"current_file\":\"" + json_escape(st.current_file) +
                    "\",\"bytes_done\":" + std::to_string(st.bytes_done) +
                    ",\"bytes_total\":" + std::to_string(st.bytes_total) +
                    ",\"bytes_out\":" + std::to_string(st.bytes_out) +
                    ",\"files_done\":" + std::to_string(st.files_done) +
                    ",\"files_total\":" + std::to_string(st.files_total) +
                    ",\"last_error\":\"" + json_escape(st.last_error) + "\"}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("GET", "/api/compressor/scan",
                           [](const HttpRequest &rq) {
    std::string root = query_param(rq.query, "root");
    if (root.empty()) root = "/mnt/usb0";
    if (!is_safe_abs_path(root)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"Invalid path\"}");
      return;
    }
    const auto items = compressor::scan_targets(root);
    std::string j = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < items.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "{\"name\":\"" + json_escape(items[i].name) + "\",\"path\":\"" +
           json_escape(items[i].path) + "\",\"size_bytes\":" +
           std::to_string(items[i].size_bytes) + ",\"is_archive\":" +
           (items[i].is_archive ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/compressor/compress",
                           [](const HttpRequest &rq) {
    std::string src, dst, err;
    int level = 3;
    (void)extract_json_string(rq.body, "src_dir", src);
    (void)extract_json_string(rq.body, "dest_file", dst);
    (void)extract_json_int(rq.body, "level", level);
    if (!is_safe_abs_path(src) || !is_safe_abs_path(dst)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"Invalid path\"}");
      return;
    }
    if (!compressor::start_compress(src, dst, level, err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/compressor/decompress",
                           [](const HttpRequest &rq) {
    std::string src, dst, err;
    (void)extract_json_string(rq.body, "src_file", src);
    (void)extract_json_string(rq.body, "dest_dir", dst);
    if (!is_safe_abs_path(src) || !is_safe_abs_path(dst)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"Invalid path\"}");
      return;
    }
    if (!compressor::start_decompress(src, dst, err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/compressor/cancel",
                           [](const HttpRequest &rq) {
    compressor::cancel();
    send_json(rq.fd, 200, "{\"ok\":true}");
  });
}

} // namespace max::daemon::remote_pkg_http::detail
