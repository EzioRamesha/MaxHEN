/* Copyright (C) 2026 MaxHEN
 *
 * Deep HttpCodec module: HTTP query/URL/JSON encoding & parsing and
 * path-traversal security guards shared across daemon Web Studio routes.
 */
#pragma once

#include <cstdint>
#include <string>

namespace max::daemon::http {

std::string json_escape(const std::string &s);
std::string url_encode(const std::string &s);
std::string url_decode(const std::string &s);
std::string query_param(const std::string &query, const std::string &key);

bool extract_json_string(const std::string &json, const std::string &key,
                         std::string &out);
bool extract_json_int(const std::string &json, const std::string &key,
                      int64_t &out);
bool extract_json_bool(const std::string &json, const std::string &key,
                       bool &out);

bool is_safe_abs_path(const std::string &path);
std::string sanitize_pkg_name(const std::string &raw);
bool is_valid_tid(const std::string &tid);

} // namespace max::daemon::http
