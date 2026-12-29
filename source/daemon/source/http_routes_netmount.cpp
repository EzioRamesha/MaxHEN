#include "http_routes_internal.hpp"

#include "daemon_netmount.hpp"
#include "http_codec.hpp"

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_string;
using http::json_escape;
using http::query_param;

void register_netmount_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/netmount/status", [](const HttpRequest &rq) {
    const auto shares = netmount::list_shares();
    const auto mounts = netmount::list_mounts();
    std::string j = "{\"ok\":true,\"shares\":[";
    for (size_t i = 0; i < shares.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "{\"name\":\"" + json_escape(shares[i].name) + "\",\"kind\":\"" +
           json_escape(shares[i].kind) + "\",\"url\":\"" +
           json_escape(shares[i].url) + "\"}";
    }
    j += "],\"mounts\":[";
    for (size_t i = 0; i < mounts.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "{\"tid\":\"" + json_escape(mounts[i].tid) +
           "\",\"local_path\":\"" + json_escape(mounts[i].local_path) +
           "\",\"mount_point\":\"" + json_escape(mounts[i].mount_point) +
           "\",\"active\":" + (mounts[i].active ? "true" : "false") + "}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/netmount/shares", [](const HttpRequest &rq) {
    std::string name, url, err;
    (void)extract_json_string(rq.body, "name", name);
    (void)extract_json_string(rq.body, "url", url);
    if (!netmount::add_share(name, url, err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("DELETE", "/api/netmount/shares", [](const HttpRequest &rq) {
    const std::string name = query_param(rq.query, "name");
    if (!netmount::remove_share(name)) {
      send_json(rq.fd, 404, "{\"ok\":false,\"error\":\"Share not found\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("GET", "/api/netmount/browse", [](const HttpRequest &rq) {
    const std::string share = query_param(rq.query, "share");
    std::vector<netmount::RemoteGameEntry> entries;
    std::string err;
    if (!netmount::browse_share(share, entries, err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    std::string j = "{\"ok\":true,\"entries\":[";
    for (size_t i = 0; i < entries.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "{\"tid\":\"" + json_escape(entries[i].tid) + "\",\"name\":\"" +
           json_escape(entries[i].name) + "\",\"url\":\"" +
           json_escape(entries[i].url) + "\"}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/netmount/mount", [](const HttpRequest &rq) {
    std::string share, tid, local_path, err;
    (void)extract_json_string(rq.body, "share", share);
    (void)extract_json_string(rq.body, "tid", tid);
    (void)extract_json_string(rq.body, "local_path", local_path);
    if (!netmount::mount_game(share, tid, local_path, err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/netmount/unmount", [](const HttpRequest &rq) {
    std::string tid, err;
    (void)extract_json_string(rq.body, "tid", tid);
    if (!netmount::unmount_game(tid, err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });
}

} // namespace max::daemon::remote_pkg_http::detail
