#include "http_routes_internal.hpp"

#include "daemon_audiopass.hpp"
#include "http_codec.hpp"

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_int;
using http::json_escape;

void register_audiopass_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/audiopass/status",
                           [](const HttpRequest &rq) {
    const auto st = audiopass::status();
    std::string j = "{\"ok\":true,\"supported\":" +
                    std::string(st.supported ? "true" : "false") +
                    ",\"active_mode\":" + std::to_string(st.active_mode) +
                    ",\"active_label\":\"" + json_escape(st.active_label) +
                    "\",\"last_error\":\"" + json_escape(st.last_error) + "\"}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/audiopass/set",
                           [](const HttpRequest &rq) {
    int mode = 0xFF;
    if (!extract_json_int(rq.body, "mode", mode)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"Missing mode\"}");
      return;
    }
    std::string err;
    if (!audiopass::set_mode(mode, &err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/audiopass/reset",
                           [](const HttpRequest &rq) {
    std::string err;
    (void)audiopass::set_mode(0xFF, &err);
    send_json(rq.fd, 200, "{\"ok\":true}");
  });
}

} // namespace max::daemon::remote_pkg_http::detail
