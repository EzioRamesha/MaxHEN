#include "daemon_gdrive.hpp"

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL

#include <curl/curl.h>

#include <cstdio>
#include <mutex>
#include <string>
#include <sys/stat.h>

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

size_t curl_read_file(char *ptr, size_t size, size_t nmemb, void *userdata) {
  auto *f = static_cast<FILE *>(userdata);
  return std::fread(ptr, size, nmemb, f);
}

size_t curl_capture_location(char *buffer, size_t size, size_t nitems,
                             void *userdata) {
  const size_t total = size * nitems;
  const std::string loc = parse_resumable_location(std::string(buffer, total));
  if (!loc.empty())
    *static_cast<std::string *>(userdata) = loc;
  return total;
}

CURL *create_curl_handle(const std::string &url, long timeout_sec,
                         HttpResponse &out) {
  if (!ensure_curl_ready()) {
    out.error = "libcurl init failed";
    return nullptr;
  }
  CURL *curl = curl_easy_init();
  if (!curl) {
    out.error = "curl_easy_init failed";
    return nullptr;
  }
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 8L);
  curl_easy_setopt(curl, CURLOPT_AUTOREFERER, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT,
                   "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                   "AppleWebKit/537.36 (KHTML, like Gecko) "
                   "Chrome/131.0.0.0 Safari/537.36");
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "/data/MaxHEN/tmp/browser_cookies.txt");
  curl_easy_setopt(curl, CURLOPT_COOKIEJAR, "/data/MaxHEN/tmp/browser_cookies.txt");
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
  curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
  struct curl_blob ca_blob {};
  ca_blob.data = const_cast<unsigned char *>(max_daemon_ca_bundle_start);
  ca_blob.len = static_cast<size_t>(max_daemon_ca_bundle_end -
                                    max_daemon_ca_bundle_start);
  ca_blob.flags = CURL_BLOB_NOCOPY;
  curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &ca_blob);
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  return curl;
}

bool perform_and_cleanup(CURL *curl, struct curl_slist *headers,
                         HttpResponse &out) {
  if (headers)
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  const CURLcode rc = curl_easy_perform(curl);
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out.status);
  if (headers)
    curl_slist_free_all(headers);
  curl_easy_cleanup(curl);
  if (rc != CURLE_OK) {
    out.error = curl_easy_strerror(rc);
    return false;
  }
  return true;
}

class CurlHttpAdapter final : public HttpClient {
public:
  bool request(const std::string &method, const std::string &url,
               const std::string &bearer, const std::string &content_type,
               const std::string &body, HttpResponse &out) override {
    out = {};
    const long timeout = (method == "POST" && body.size() > 65536) ? 600L : 120L;
    CURL *curl = create_curl_handle(url, timeout, out);
    if (!curl)
      return false;

    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out.body);

    struct curl_slist *headers = nullptr;
    if (!bearer.empty()) {
      const std::string auth = "Authorization: Bearer " + bearer;
      headers = curl_slist_append(headers, auth.c_str());
    }
    if (!content_type.empty()) {
      const std::string ct = "Content-Type: " + content_type;
      headers = curl_slist_append(headers, ct.c_str());
    }

    if (method == "POST") {
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                       static_cast<curl_off_t>(body.size()));
    } else if (method == "HEAD") {
      curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (method != "GET") {
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
    }
    return perform_and_cleanup(curl, headers, out);
  }

  bool download_to_file(const std::string &url, const std::string &bearer,
                        const std::string &dest_path,
                        HttpResponse &out) override {
    out = {};
    FILE *f = std::fopen(dest_path.c_str(), "wb");
    if (!f) {
      out.error = "Failed to open temp file for download";
      return false;
    }
    CURL *curl = create_curl_handle(url, 600L, out);
    if (!curl) {
      std::fclose(f);
      return false;
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_file);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);

    struct curl_slist *headers = nullptr;
    if (!bearer.empty()) {
      const std::string auth = "Authorization: Bearer " + bearer;
      headers = curl_slist_append(headers, auth.c_str());
    }

    const bool ok = perform_and_cleanup(curl, headers, out);
    std::fclose(f);
    return ok;
  }

  bool upload_resumable(const std::string &method, const std::string &init_url,
                        const std::string &bearer,
                        const std::string &metadata_json,
                        const std::string &file_content_type,
                        const std::string &file_path,
                        HttpResponse &out) override {
    out = {};
    struct stat st {};
    if (::stat(file_path.c_str(), &st) != 0 || st.st_size <= 0) {
      out.error = "Save archive is empty or unreadable";
      return false;
    }
    const auto file_size = static_cast<curl_off_t>(st.st_size);

    // Step 1: Initiate Google Drive resumable upload session.
    std::string session_uri;
    {
      CURL *curl = create_curl_handle(init_url, 120L, out);
      if (!curl)
        return false;
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
      if (!method.empty() && method != "POST")
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, metadata_json.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                       static_cast<curl_off_t>(metadata_json.size()));
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out.body);
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_capture_location);
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &session_uri);

      struct curl_slist *headers = nullptr;
      if (!bearer.empty()) {
        const std::string auth = "Authorization: Bearer " + bearer;
        headers = curl_slist_append(headers, auth.c_str());
      }
      headers = curl_slist_append(
          headers, "Content-Type: application/json; charset=UTF-8");
      const std::string x_ct = "X-Upload-Content-Type: " + file_content_type;
      headers = curl_slist_append(headers, x_ct.c_str());
      const std::string x_len =
          "X-Upload-Content-Length: " + std::to_string(st.st_size);
      headers = curl_slist_append(headers, x_len.c_str());

      if (!perform_and_cleanup(curl, headers, out))
        return false;
      if (out.status != 200 || session_uri.empty()) {
        if (session_uri.empty() && out.status == 200)
          out.error = "Missing resumable upload Location header";
        return out.status != 200; // Let caller format HTTP error response
      }
    }

    // Step 2: Stream file directly from disk via PUT (zero full-file RAM copy).
    FILE *f = std::fopen(file_path.c_str(), "rb");
    if (!f) {
      out.error = "Failed to open archive for streaming upload";
      return false;
    }
    out = {};
    CURL *curl = create_curl_handle(session_uri, 1800L, out);
    if (!curl) {
      std::fclose(f);
      return false;
    }
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, curl_read_file);
    curl_easy_setopt(curl, CURLOPT_READDATA, f);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, file_size);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out.body);

    struct curl_slist *headers = nullptr;
    const std::string ct = "Content-Type: " + file_content_type;
    headers = curl_slist_append(headers, ct.c_str());
    headers = curl_slist_append(headers, "Expect:");

    const bool ok = perform_and_cleanup(curl, headers, out);
    std::fclose(f);
    return ok;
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
