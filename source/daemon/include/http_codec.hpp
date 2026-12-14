/* Copyright (C) 2026 MaxHEN
 *
 * Deep HttpCodec module: HTTP query/URL/JSON encoding & parsing and
 * path-traversal security guards shared across daemon Web Studio routes.
 */
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace max::daemon::http {

std::string json_escape(std::string_view s);
std::string url_encode(std::string_view s);
std::string url_decode(std::string_view s);
std::string query_param(std::string_view query, std::string_view key);

bool extract_json_string(std::string_view json, std::string_view key,
                         std::string &out);
bool extract_json_int(std::string_view json, std::string_view key,
                      int64_t &out);
bool extract_json_int(std::string_view json, std::string_view key, int &out);
bool extract_json_u64(std::string_view json, std::string_view key,
                      uint64_t &out);
bool extract_json_bool(std::string_view json, std::string_view key, bool &out);

bool is_safe_abs_path(std::string_view path);
std::string sanitize_pkg_name(std::string_view raw);
bool is_valid_tid(std::string_view tid);

} // namespace max::daemon::http
