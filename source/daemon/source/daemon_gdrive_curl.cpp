#include "daemon_gdrive.hpp"

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL

#include <curl/curl.h>

#include <cstdio>
#include <mutex>
#include <string>

__asm__(
    ".pushsection .rodata\n"
    ".balign 16\n"
    ".global max_daemon_ca_bundle_start\n"
    "max_daemon_ca_bundle_start:\n"
    ".incbin \"" MAX_CURL_CA_BUNDLE "\"\n"
    ".global max_daemon_ca_bundle_end\n"
    "max_daemon_ca_bundle_end:\n"
    ".popsection\n");
extern "C" const unsigned char max_daemon_ca_bundle_start[];
extern "C" const unsigned char max_daemon_ca_bundle_end[];

namespace max::daemon::gdrive {
namespace {

bool ensure_curl_ready() {
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, []() {
    ok = (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
  });
  return ok;
}

size_t curl_write_str(char *ptr, size_t size, size_t nmemb, void *userdata) {
  auto *out = static_cast<std::string *>(userdata);
  const size_t total = size * nmemb;
  out->append(ptr, total);
  return total;
}

size_t curl_write_file(char *ptr, size_t size, size_t nmemb, void *userdata) {
  auto *f = static_cast<FILE *>(userdata);
  return std::fwrite(ptr, size, nmemb, f);
}

void setup_curl_common(CURL *curl) {
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
  struct curl_blob ca_blob {};
  ca_blob.data = const_cast<unsigned char *>(max_daemon_ca_bundle_start);
  ca_blob.len = static_cast<size_t>(max_daemon_ca_bundle_end -
                                    max_daemon_ca_bundle_start);
  ca_blob.flags = CURL_BLOB_NOCOPY;
  curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &ca_blob);
}

class CurlHttpAdapter final : public HttpClient {
public:
  bool request(const std::string &method, const std::string &url,
               const std::string &bearer, const std::string &content_type,
               const std::string &body, long &out_code, std::string &out_resp,
               std::string &out_err) override {
    out_code = 0;
    out_resp.clear();
    if (!ensure_curl_ready()) {
      out_err = "libcurl init failed";
      return false;
    }
    CURL *curl = curl_easy_init();
    if (!curl) {
      out_err = "curl_easy_init failed";
      return false;
    }
    setup_curl_common(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out_resp);

    struct curl_slist *headers = nullptr;
    if (!bearer.empty()) {
      std::string auth = "Authorization: Bearer " + bearer;
      headers = curl_slist_append(headers, auth.c_str());
    }
    if (!content_type.empty()) {
      std::string ct = "Content-Type: " + content_type;
      headers = curl_slist_append(headers, ct.c_str());
    }
    if (headers)
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    if (method == "POST") {
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                       static_cast<curl_off_t>(body.size()));
      if (body.size() > 65536)
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
    } else if (method != "GET") {
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    }

    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out_code);
    if (headers)
      curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
      out_err = curl_easy_strerror(rc);
      return false;
    }
    return true;
  }

  bool download_to_file(const std::string &url, const std::string &bearer,
                        const std::string &dest_path, long &out_code,
                        std::string &out_err) override {
    out_code = 0;
    if (!ensure_curl_ready()) {
      out_err = "libcurl init failed";
      return false;
    }
    FILE *f = std::fopen(dest_path.c_str(), "wb");
    if (!f) {
      out_err = "Failed to open temp file for download";
      return false;
    }
    CURL *curl = curl_easy_init();
    if (!curl) {
      std::fclose(f);
      out_err = "curl_easy_init failed";
      return false;
    }
    setup_curl_common(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_file);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);

    struct curl_slist *headers = nullptr;
    if (!bearer.empty()) {
      std::string auth = "Authorization: Bearer " + bearer;
      headers = curl_slist_append(headers, auth.c_str());
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }

    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out_code);
    if (headers)
      curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    std::fclose(f);

    if (rc != CURLE_OK) {
      out_err = curl_easy_strerror(rc);
      return false;
    }
    return true;
  }
};

} // namespace

HttpClient *default_curl_http_client() {
  static CurlHttpAdapter adapter;
  return &adapter;
}

} // namespace max::daemon::gdrive

#else

namespace max::daemon::gdrive {

HttpClient *default_curl_http_client() { return nullptr; }

} // namespace max::daemon::gdrive

#endif
