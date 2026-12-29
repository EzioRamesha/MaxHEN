#include "http_routes_internal.hpp"

#include "daemon_folders.hpp"
#include "http_codec.hpp"

#include <sstream>

namespace max::daemon::remote_pkg_http::detail {

using http::HttpRequest;
using http::HttpRouter;
using http::extract_json_string;
using http::json_escape;

namespace {

std::vector<std::string> split_tids_csv(const std::string &csv) {
  std::vector<std::string> out;
  std::stringstream ss(csv);
  std::string item;
  while (std::getline(ss, item, ',')) {
    while (!item.empty() && item.front() == ' ') item.erase(item.begin());
    while (!item.empty() && item.back() == ' ') item.pop_back();
    if (!item.empty()) out.push_back(item);
  }
  return out;
}

} // namespace

void register_folders_routes(HttpRouter &api) {
  (void)api.register_route("GET", "/api/folders/list", [](const HttpRequest &rq) {
    const auto list = folders::list_folders();
    std::string j = "{\"ok\":true,\"folders\":[";
    for (size_t i = 0; i < list.size(); i++) {
      if (i > 0) j.push_back(',');
      j += "{\"name\":\"" + json_escape(list[i].name) + "\",\"titles\":[";
      for (size_t t = 0; t < list[i].titles.size(); t++) {
        if (t > 0) j.push_back(',');
        j += "\"" + json_escape(list[i].titles[t]) + "\"";
      }
      j += "]}";
    }
    j += "]}";
    send_json(rq.fd, 200, j);
  });

  (void)api.register_route("POST", "/api/folders/create", [](const HttpRequest &rq) {
    std::string name, tids_csv, err;
    (void)extract_json_string(rq.body, "name", name);
    (void)extract_json_string(rq.body, "titles", tids_csv);
    if (!folders::create_folder(name, split_tids_csv(tids_csv), err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/folders/rename", [](const HttpRequest &rq) {
    std::string old_name, new_name, err;
    (void)extract_json_string(rq.body, "old_name", old_name);
    (void)extract_json_string(rq.body, "new_name", new_name);
    if (!folders::rename_folder(old_name, new_name, err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/folders/delete", [](const HttpRequest &rq) {
    std::string name, err;
    (void)extract_json_string(rq.body, "name", name);
    if (!folders::delete_folder(name, err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });

  (void)api.register_route("POST", "/api/folders/set_titles",
                           [](const HttpRequest &rq) {
    std::string name, tids_csv, err;
    (void)extract_json_string(rq.body, "name", name);
    (void)extract_json_string(rq.body, "titles", tids_csv);
    if (!folders::set_folder_titles(name, split_tids_csv(tids_csv), err)) {
      send_json(rq.fd, 400, "{\"ok\":false,\"error\":\"" + json_escape(err) + "\"}");
      return;
    }
    send_json(rq.fd, 200, "{\"ok\":true}");
  });
}

} // namespace max::daemon::remote_pkg_http::detail
