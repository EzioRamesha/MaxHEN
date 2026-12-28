#include "url_resolver.hpp"

#include "daemon_gdrive.hpp"
#include "max_cjson.hpp"

#include <cctype>
#include <cstring>
#include <string>
#include <string_view>

namespace max::daemon::http {
namespace {

bool is_id_char(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
}

std::string take_id(std::string_view s) {
  size_t n = 0;
  while (n < s.size() && is_id_char(s[n]))
    ++n;
  return std::string(s.substr(0, n));
}

std::string query_param(std::string_view path, std::string_view key) {
  const size_t q = path.find('?');
  if (q == std::string_view::npos)
    return "";
  std::string_view rest = path.substr(q + 1);
  while (!rest.empty()) {
    const size_t amp = rest.find('&');
    const std::string_view pair =
        amp == std::string_view::npos ? rest : rest.substr(0, amp);
    if (pair.size() > key.size() + 1 && pair.starts_with(key) &&
        pair[key.size()] == '=') {
      return take_id(pair.substr(key.size() + 1));
    }
    if (amp == std::string_view::npos)
      break;
    rest.remove_prefix(amp + 1);
  }
  return "";
}

bool split_url(std::string_view url, std::string &host, std::string_view &path) {
  std::string_view s;
  if (url.size() > 8 && strncasecmp(url.data(), "https://", 8) == 0)
    s = url.substr(8);
  else if (url.size() > 7 && strncasecmp(url.data(), "http://", 7) == 0)
    s = url.substr(7);
  else
    return false;

  if (s.size() > 4 && strncasecmp(s.data(), "www.", 4) == 0)
    s.remove_prefix(4);
  const size_t end = s.find_first_of("/?#");
  if (end == 0)
    return false;
  const std::string_view h = end == std::string_view::npos ? s : s.substr(0, end);
  host.resize(h.size());
  for (size_t i = 0; i < h.size(); ++i)
    host[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(h[i])));
  path = end == std::string_view::npos ? std::string_view("/") : s.substr(end);
  return true;
}

std::string base64_decode_str(std::string_view in) {
  static constexpr int kDec[256] = {
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
      52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
      -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
      15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
      -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
      41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
      -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
  };
  std::string out;
  unsigned acc = 0, bits = 0;
  for (unsigned char c : in) {
    if (c == '=')
      break;
    const int v = kDec[c];
    if (v < 0)
      continue;
    acc = (acc << 6) | static_cast<unsigned>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((acc >> bits) & 0xffu));
    }
  }
  return out;
}

std::string extract_attr(std::string_view html, size_t pos,
                         std::string_view attr) {
  const size_t k = html.find(attr, pos);
  if (k == std::string_view::npos)
    return "";
  size_t vstart = k + attr.size();
  const size_t vend = html.find('"', vstart);
  if (vend == std::string_view::npos || vend <= vstart)
    return "";
  std::string out;
  for (size_t i = vstart; i < vend; ++i) {
    if (html.substr(i, 5) == "&amp;") {
      out.push_back('&');
      i += 4;
    } else {
      out.push_back(html[i]);
    }
  }
  return out;
}

} // namespace

bool rewrite_hoster_url(const std::string &url, std::string &out_url) {
  std::string host;
  std::string_view path;
  if (!split_url(url, host, path))
    return false;

  if (host == "pixeldrain.com" && path.starts_with("/u/")) {
    const std::string id = take_id(path.substr(3));
    if (!id.empty()) {
      out_url = "https://pixeldrain.com/api/file/" + id + "?download";
      return true;
    }
  }

  if (host == "drive.google.com" || host == "docs.google.com") {
    std::string id;
    if (path.starts_with("/file/")) {
      const size_t d = path.find("/d/");
      if (d != std::string_view::npos)
        id = take_id(path.substr(d + 3));
    } else if (path.starts_with("/open") || path.starts_with("/uc")) {
      id = query_param(path, "id");
    }
    if (!id.empty()) {
      const std::string rk = query_param(path, "resourcekey");
      out_url = "https://drive.usercontent.google.com/download?id=" + id +
                "&export=download&confirm=t" +
                (rk.empty() ? "" : ("&resourcekey=" + rk));
      return true;
    }
  }

  if (host == "dropbox.com" &&
      (path.starts_with("/s/") || path.starts_with("/scl/") ||
       path.starts_with("/sh/"))) {
    const size_t hash = url.find('#');
    const size_t q = url.find('?');
    const size_t base_end = (q != std::string::npos && (hash == std::string::npos || q < hash))
                                ? q
                                : (hash != std::string::npos ? hash : url.size());
    std::string res = url.substr(0, base_end);
    char sep = '?';
    if (q != std::string::npos && (hash == std::string::npos || q < hash)) {
      const size_t q_end = hash != std::string::npos ? hash : url.size();
      std::string_view qs(url.data() + q + 1, q_end - (q + 1));
      while (!qs.empty()) {
        const size_t amp = qs.find('&');
        const std::string_view arg =
            amp == std::string_view::npos ? qs : qs.substr(0, amp);
        if (!arg.empty() && !arg.starts_with("dl=") && !arg.starts_with("raw=")) {
          res.push_back(sep);
          res.append(arg);
          sep = '&';
        }
        if (amp == std::string_view::npos)
          break;
        qs.remove_prefix(amp + 1);
      }
    }
    res.push_back(sep);
    res += "dl=1";
    out_url = std::move(res);
    return true;
  }

  if (host == "github.com") {
    const size_t s1 = path.find('/', 1);
    const size_t s2 = s1 != std::string_view::npos ? path.find('/', s1 + 1)
                                                   : std::string_view::npos;
    if (s2 != std::string_view::npos && path.substr(s2).starts_with("/blob/")) {
      const size_t end = path.find_first_of("?#", s2 + 6);
      const std::string_view tail =
          end == std::string_view::npos
              ? path.substr(s2 + 6)
              : path.substr(s2 + 6, end - (s2 + 6));
      out_url = "https://github.com" + std::string(path.substr(0, s2)) +
                "/raw/" + std::string(tail);
      return true;
    }
  }

  return false;
}

std::string url_encode_param(std::string_view s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 2);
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

std::string resolve_mediafire(const std::string &url,
                              max::daemon::gdrive::HttpClient *hc) {
  max::daemon::gdrive::HttpResponse resp;
  if (!hc->request("GET", url, "", "", "", resp) || resp.status < 200 ||
      resp.status >= 400 || resp.body.empty()) {
    return url;
  }
  const std::string_view html(resp.body);
  size_t btn = html.find("id=\"downloadButton\"");
  if (btn == std::string_view::npos)
    btn = html.find("id='downloadButton'");
  if (btn == std::string_view::npos)
    return url;

  const size_t tag_start = html.rfind('<', btn);
  const size_t search_from =
      tag_start == std::string_view::npos ? btn : tag_start;
  const std::string scrambled =
      extract_attr(html, search_from, "data-scrambled-url=\"");
  if (!scrambled.empty()) {
    const std::string decoded = base64_decode_str(scrambled);
    if (decoded.rfind("http://", 0) == 0 || decoded.rfind("https://", 0) == 0)
      return decoded;
  }
  const std::string href = extract_attr(html, search_from, "href=\"");
  if (href.rfind("http://", 0) == 0 || href.rfind("https://", 0) == 0)
    return href;
  return url;
}

std::string resolve_gofile(const std::string &url, std::string_view path,
                           max::daemon::gdrive::HttpClient *hc) {
  if (!path.starts_with("/d/"))
    return url;
  const std::string content_id = take_id(path.substr(3));
  if (content_id.empty())
    return url;

  max::daemon::gdrive::HttpResponse acc_resp;
  if (!hc->request("POST", "https://api.gofile.io/accounts", "", "", "",
                   acc_resp) ||
      acc_resp.status < 200 || acc_resp.status >= 300 ||
      acc_resp.body.empty()) {
    return url;
  }
  max_cjson::Root acc_json(acc_resp.body);
  cJSON *acc_data =
      acc_json ? cJSON_GetObjectItemCaseSensitive(acc_json.get(), "data")
               : nullptr;
  const char *token_c =
      acc_data ? max_cjson::string_item(acc_data, "token") : nullptr;
  if (!token_c || !*token_c)
    return url;

  const std::string api_url = "https://api.gofile.io/contents/" + content_id +
                              "?wt=4fd6sg89d7s6";
  max::daemon::gdrive::HttpResponse c_resp;
  if (!hc->request("GET", api_url, token_c, "", "", c_resp) ||
      c_resp.status < 200 || c_resp.status >= 300 || c_resp.body.empty()) {
    return url;
  }
  max_cjson::Root c_json(c_resp.body);
  cJSON *c_data = c_json ? cJSON_GetObjectItemCaseSensitive(c_json.get(), "data")
                         : nullptr;
  cJSON *children =
      c_data ? cJSON_GetObjectItemCaseSensitive(c_data, "children") : nullptr;
  if (!cJSON_IsObject(children))
    return url;

  for (cJSON *child = children->child; child; child = child->next) {
    const char *link = max_cjson::string_item(child, "link");
    if (link &&
        (std::strncmp(link, "http://", 7) == 0 ||
         std::strncmp(link, "https://", 8) == 0)) {
      return link;
    }
  }
  return url;
}

std::string resolve_akirabox(const std::string &url,
                             max::daemon::gdrive::HttpClient *hc) {
  const std::string api =
      "https://akirabox.com/api/files?url=" + url_encode_param(url);
  max::daemon::gdrive::HttpResponse resp;
  if (hc->request("GET", api, "", "", "", resp) && resp.status >= 200 &&
      resp.status < 300 && !resp.body.empty()) {
    max_cjson::Root json(resp.body);
    cJSON *data =
        json ? cJSON_GetObjectItemCaseSensitive(json.get(), "data") : nullptr;
    cJSON *obj = cJSON_IsObject(data) ? data : json.get();
    const char *link = obj ? max_cjson::string_item(obj, "link") : nullptr;
    if (link &&
        (std::strncmp(link, "http://", 7) == 0 ||
         std::strncmp(link, "https://", 8) == 0)) {
      return link;
    }
  }
  return url;
}

std::string resolve_vikingfile(const std::string &url, std::string_view path,
                               max::daemon::gdrive::HttpClient *hc) {
  if (path.starts_with("/d/"))
    return url;
  max::daemon::gdrive::HttpResponse resp;
  if (!hc->request("GET", url, "", "", "", resp) || resp.status < 200 ||
      resp.status >= 400 || resp.body.empty()) {
    return url;
  }
  const std::string_view html(resp.body);
  size_t pos = 0;
  while (pos < html.size()) {
    const size_t h = html.find("href=", pos);
    if (h == std::string_view::npos)
      break;
    const size_t q = h + 5;
    if (q >= html.size() || (html[q] != '"' && html[q] != '\'')) {
      pos = q;
      continue;
    }
    const char quote = html[q];
    const size_t end = html.find(quote, q + 1);
    if (end == std::string_view::npos)
      break;
    const std::string_view link = html.substr(q + 1, end - (q + 1));
    if (link.starts_with("/d/") && link.size() > 3) {
      return "https://vikingfile.com" + std::string(link);
    }
    if ((link.starts_with("http://") || link.starts_with("https://")) &&
        link.find("vikingfile.com/d/") != std::string_view::npos) {
      return std::string(link);
    }
    pos = end + 1;
  }
  return url;
}

std::string resolve_direct_download_url(const std::string &url) {
  std::string rewritten;
  if (rewrite_hoster_url(url, rewritten))
    return rewritten;

  std::string host;
  std::string_view path;
  if (!split_url(url, host, path))
    return url;

  auto *hc = max::daemon::gdrive::default_curl_http_client();
  if (!hc)
    return url;

  if (host == "mediafire.com" && path.starts_with("/file/"))
    return resolve_mediafire(url, hc);
  if (host == "gofile.io")
    return resolve_gofile(url, path, hc);
  if (host == "akirabox.com")
    return resolve_akirabox(url, hc);
  if (host == "vikingfile.com")
    return resolve_vikingfile(url, path, hc);

  return url;
}

} // namespace max::daemon::http
