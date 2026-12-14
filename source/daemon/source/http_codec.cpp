/* Copyright (C) 2026 MaxHEN
 *
 * Deep HttpCodec module implementation.
 */
#include "http_codec.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace max::daemon::http {

std::string json_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (c < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
        out += buf;
      } else {
        out.push_back(static_cast<char>(c));
      }
      break;
    }
  }
  return out;
}

std::string url_encode(const std::string &s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0xF]);
      out.push_back(kHex[c & 0xF]);
    }
  }
  return out;
}

std::string url_decode(const std::string &s) {
  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
      return 10 + (c - 'A');
    return -1;
  };
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hex_val(s[i + 1]);
      const int lo = hex_val(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    } else if (s[i] == '+') {
      out.push_back(' ');
      continue;
    }
    out.push_back(s[i]);
  }
  return out;
}

std::string query_param(const std::string &query, const std::string &key) {
  size_t pos = 0;
  while (pos < query.size()) {
    size_t amp = query.find('&', pos);
    if (amp == std::string::npos)
      amp = query.size();
    const size_t eq = query.find('=', pos);
    if (eq != std::string::npos && eq < amp) {
      if (query.compare(pos, eq - pos, key) == 0) {
        return url_decode(query.substr(eq + 1, amp - eq - 1));
      }
    }
    pos = amp + 1;
  }
  return {};
}

bool extract_json_string(const std::string &json, const std::string &key,
                         std::string &out) {
  const std::string needle = "\"" + key + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos)
    return false;
  pos += needle.size();
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
          json[pos] == '\n')) {
    ++pos;
  }
  if (pos >= json.size() || json[pos] != ':')
    return false;
  ++pos;
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' ||
          json[pos] == '\n')) {
    ++pos;
  }
  if (pos >= json.size() || json[pos] != '"')
    return false;
  ++pos;
  std::string val;
  while (pos < json.size()) {
    const char c = json[pos++];
    if (c == '\\' && pos < json.size()) {
      const char e = json[pos++];
      switch (e) {
      case '"':
        val.push_back('"');
        break;
      case '\\':
        val.push_back('\\');
        break;
      case '/':
        val.push_back('/');
        break;
      case 'n':
        val.push_back('\n');
        break;
      case 'r':
        val.push_back('\r');
        break;
      case 't':
        val.push_back('\t');
        break;
      default:
        val.push_back(e);
        break;
      }
      continue;
    }
    if (c == '"') {
      out = std::move(val);
      return true;
    }
    val.push_back(c);
  }
  return false;
}

bool extract_json_int(const std::string &json, const std::string &key,
                      int64_t &out) {
  const std::string needle = "\"" + key + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos)
    return false;
  pos += needle.size();
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) {
    ++pos;
  }
  if (pos >= json.size())
    return false;
  char *end = nullptr;
  const long long v = std::strtoll(json.c_str() + pos, &end, 10);
  if (end == json.c_str() + pos)
    return false;
  out = static_cast<int64_t>(v);
  return true;
}

bool extract_json_bool(const std::string &json, const std::string &key,
                       bool &out) {
  const std::string needle = "\"" + key + "\"";
  size_t pos = json.find(needle);
  if (pos == std::string::npos)
    return false;
  pos += needle.size();
  while (pos < json.size() &&
         (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) {
    ++pos;
  }
  if (json.compare(pos, 4, "true") == 0) {
    out = true;
    return true;
  }
  if (json.compare(pos, 5, "false") == 0) {
    out = false;
    return true;
  }
  return false;
}

bool is_safe_abs_path(const std::string &path) {
  if (path.empty() || path[0] != '/')
    return false;
  if (path.find('\0') != std::string::npos)
    return false;
  size_t pos = 0;
  while (pos < path.size()) {
    const size_t next = path.find('/', pos);
    const size_t len =
        (next == std::string::npos) ? (path.size() - pos) : (next - pos);
    if (len == 2 && path[pos] == '.' && path[pos + 1] == '.')
      return false;
    if (next == std::string::npos)
      break;
    pos = next + 1;
  }
  return true;
}

std::string sanitize_pkg_name(const std::string &raw) {
  const size_t sl = raw.find_last_of("/\\");
  const std::string base = (sl == std::string::npos) ? raw : raw.substr(sl + 1);
  std::string out;
  out.reserve(base.size());
  for (unsigned char c : base) {
    if (std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == ' ') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('_');
    }
  }
  if (out.empty() || out == "." || out == "..")
    return "upload.pkg";
  if (out.size() < 4 ||
      (out.compare(out.size() - 4, 4, ".pkg") != 0 &&
       out.compare(out.size() - 4, 4, ".PKG") != 0)) {
    out += ".pkg";
  }
  return out;
}

bool is_valid_tid(const std::string &tid) {
  if (tid.size() != 9)
    return false;
  for (size_t i = 0; i < 4; ++i) {
    if (!std::isupper(static_cast<unsigned char>(tid[i])))
      return false;
  }
  for (size_t i = 4; i < 9; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(tid[i])))
      return false;
  }
  return true;
}

} // namespace max::daemon::http
