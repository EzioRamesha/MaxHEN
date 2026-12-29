#include "http_routes_internal.hpp"

#include "daemon_tabshifter.hpp"
#include "http_codec.hpp"

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_bool;
using http::extract_json_string;
using http::json_escape;

void register_tabshifter_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/tabshifter/apps",
                           [](const HttpRequest &rq) {
    std::vector<tabshifter::AppTabEntry> apps;
    std::string err;
    if (!tabshifter::list_apps(apps, err)) {
      send_json(rq.fd, 200,
                "{\"ok\":true,\"apps\":[],\"note\":\"" + json_escape(err) +
                    "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"apps\":[";
    for (size_t i = 0; i < apps.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "{\"title_id\":\"" + json_escape(apps[i].title_id) +
           "\",\"title_name\":\"" + json_escape(apps[i].title_name) +
           "\",\"tab\":\"" + json_escape(apps[i].tab) +
           "\",\"update_blocked\":" +
           (apps[i].update_blocked ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/tabshifter/move",
                           [](const HttpRequest &rq) {
    std::string tid, tab, err;
    (void)extract_json_string(rq.body, "title_id", tid);
    (void)extract_json_string(rq.body, "tab", tab);
    if (!tabshifter::move_app_tab(tid, tab, err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/tabshifter/block-update",
                           [](const HttpRequest &rq) {
    std::string tid, err;
    bool block = true;
    (void)extract_json_string(rq.body, "title_id", tid);
    (void)extract_json_bool(rq.body, "block", block);
    if (!tabshifter::set_update_blocked(tid, block, err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/tabshifter/restore-backup",
                           [](const HttpRequest &rq) {
    std::string err;
    if (!tabshifter::restore_db_backup(err)) {
      send_json(rq.fd, 400,
                "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });
}

} // namespace max::daemon::remote_pkg_http::detail
