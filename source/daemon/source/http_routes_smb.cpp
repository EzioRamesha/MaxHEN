#include "http_routes_internal.hpp"

#include "daemon_smb.hpp"
#include "http_codec.hpp"

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_bool;
using http::extract_json_int;
using http::extract_json_string;
using http::json_escape;

void register_smb_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/smb/status", [](const HttpRequest &rq) {
    const auto st = smb::status();
    std::string j = "{\"ok\":true,\"running\":" +
                    std::string(st.running ? "true" : "false") +
                    ",\"active_port\":" + std::to_string(st.active_port) +
                    ",\"active_clients\":" + std::to_string(st.active_clients) +
                    ",\"bytes_sent\":" + std::to_string(st.bytes_sent) +
                    ",\"bytes_received\":" + std::to_string(st.bytes_received) +
                    ",\"last_error\":\"" + json_escape(st.last_error) +
                    "\",\"server_name\":\"" +
                    json_escape(st.config.server_name) + "\",\"shares\":[";
    for (size_t i = 0; i < st.shares.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "{\"name\":\"" + json_escape(st.shares[i].name) + "\",\"path\":\"" +
           json_escape(st.shares[i].path) + "\",\"free_bytes\":" +
           std::to_string(st.shares[i].free_bytes) + ",\"total_bytes\":" +
           std::to_string(st.shares[i].total_bytes) + "}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/smb/toggle", [](const HttpRequest &rq) {
    bool enable = false;
    int port = 445;
    (void)extract_json_bool(rq.body, "enable", enable);
    (void)extract_json_int(rq.body, "port", port);
    if (port <= 0 || port > 65535) {
      port = 445;
    }
    if (enable) {
      std::string err;
      if (!smb::start(static_cast<uint16_t>(port), &err)) {
        send_json(rq.fd, 500,
                  "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
        return;
      }
    } else {
      smb::stop();
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/smb/config", [](const HttpRequest &rq) {
    auto cfg = smb::status().config;
    int port = cfg.port;
    if (extract_json_int(rq.body, "port", port) && port > 0 && port <= 65535) {
      cfg.port = static_cast<uint16_t>(port);
    }
    (void)extract_json_bool(rq.body, "guest_allowed", cfg.guest_allowed);
    (void)extract_json_string(rq.body, "server_name", cfg.server_name);
    smb::set_config(cfg);
    send_json(rq.fd, 200, "{\"ok\":true}");
  });
}

} // namespace max::daemon::remote_pkg_http::detail
