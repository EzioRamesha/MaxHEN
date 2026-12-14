/* Copyright (C) 2026 MaxHEN
 *
 * Deep HttpRouter module: duplicate-rejecting table-driven HTTP dispatch.
 * Structurally prevents silent unreachable duplicate route registrations.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace max::daemon::http {

struct HttpRequest {
  int fd = -1;
  std::string method;
  std::string path;
  std::string query;
  std::string body;
  std::string headers;
  const std::string *raw_req = nullptr;
  size_t body_off = 0;
  uint64_t content_len = 0;
};

using RouteHandler = std::function<void(const HttpRequest &)>;

class HttpRouter {
public:
  /** Registers an exact (method, path) route. Returns false on duplicate. */
  bool register_route(const std::string &method, const std::string &path,
                      RouteHandler handler);

  /** Registers a prefix (method, path_prefix) route. Returns false on duplicate. */
  bool register_prefix(const std::string &method,
                       const std::string &path_prefix, RouteHandler handler);

  /** Dispatches req to the matching handler. Returns false if no route matches. */
  bool dispatch(const HttpRequest &req) const;

  size_t exact_route_count() const { return exact_.size(); }
  size_t prefix_route_count() const { return prefixes_.size(); }

private:
  using Key = std::pair<std::string, std::string>;
  std::map<Key, RouteHandler> exact_;
  std::vector<std::pair<Key, RouteHandler>> prefixes_;
};

} // namespace max::daemon::http
