/* Copyright (C) 2026 MaxHEN
 *
 * Deep HttpRouter module implementation.
 */
#include "http_router.hpp"

#ifndef MAX_HOST_TEST
#include <max/log.h>
#endif

namespace max::daemon::http {

bool HttpRouter::register_route(const std::string &method,
                                const std::string &path, RouteHandler handler) {
  if (method.empty() || path.empty() || !handler)
    return false;
  const Key k{method, path};
  if (exact_.find(k) != exact_.end()) {
#ifndef MAX_HOST_TEST
    LOG_ERROR("[http-router] Duplicate route rejected: %s %s", method.c_str(),
              path.c_str());
#endif
    return false;
  }
  exact_.emplace(k, std::move(handler));
  return true;
}

bool HttpRouter::register_prefix(const std::string &method,
                                 const std::string &path_prefix,
                                 RouteHandler handler) {
  if (method.empty() || path_prefix.empty() || !handler)
    return false;
  const Key k{method, path_prefix};
  for (const auto &entry : prefixes_) {
    if (entry.first == k) {
#ifndef MAX_HOST_TEST
      LOG_ERROR("[http-router] Duplicate prefix route rejected: %s %s",
                method.c_str(), path_prefix.c_str());
#endif
      return false;
    }
  }
  prefixes_.emplace_back(k, std::move(handler));
  return true;
}

bool HttpRouter::dispatch(const HttpRequest &req) const {
  const auto it = exact_.find(Key{req.method, req.path});
  if (it != exact_.end()) {
    it->second(req);
    return true;
  }
  for (const auto &entry : prefixes_) {
    if (entry.first.first == req.method &&
        req.path.rfind(entry.first.second, 0) == 0) {
      entry.second(req);
      return true;
    }
  }
  return false;
}

} // namespace max::daemon::http
