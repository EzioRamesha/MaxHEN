#include "http_routes_internal.hpp"

#include "daemon_audiobridge.hpp"
#include "http_codec.hpp"

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_int;
using http::json_escape;

void register_audiobridge_routes(HttpRouter &api, HttpRouter &stream) {
  (void)api.register_route("GET", "/api/audiobridge/status",
                           [](const HttpRequest &rq) {
    const auto st = audiobridge::status();
    std::string j = "{\"ok\":true,\"supported\":" +
                    std::string(st.supported ? "true" : "false") +
                    ",\"running\":" + (st.running ? "true" : "false") +
                    ",\"gain_pct\":" + std::to_string(st.gain_pct) +
                    ",\"active_clients\":" + std::to_string(st.active_clients) +
                    ",\"frames_captured\":" +
                    std::to_string(st.frames_captured) +
                    ",\"session_reopens\":" +
                    std::to_string(st.session_reopens) + ",\"last_error\":\"" +
                    json_escape(st.last_error) + "\"}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/audiobridge/start",
                           [](const HttpRequest &rq) {
    std::string err;
    if (!audiobridge::start(&err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/audiobridge/stop",
                           [](const HttpRequest &rq) {
    audiobridge::stop();
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/audiobridge/gain",
                           [](const HttpRequest &rq) {
    int gain = 100;
    if (extract_json_int(rq.body, "gain_pct", gain)) {
      audiobridge::set_gain(gain);
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)stream.register_route("GET", "/api/audiobridge/stream",
                              [](const HttpRequest &rq) {
    audiobridge::handle_http_stream(rq.fd);
  });
}

} // namespace max::daemon::remote_pkg_http::detail
