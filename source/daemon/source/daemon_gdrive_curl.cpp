#include "daemon_gdrive.hpp"

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL

#include <curl/curl.h>

#include <cctype>
#include <cstdio>
#include <cstring>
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
  std::string line(buffer, total);
  if (line.size() >= 9) {
    std::string prefix = line.substr(0, 9);
    for (char &c : prefix)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (prefix == "location:") {
      std::string val = line.substr(9);
      while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
        val.erase(val.begin());
      while (!val.empty() &&
             (val.back() == '\r' || val.back() == '\n' || val.back() == ' '))
        val.pop_back();
      if (!val.empty())
        *static_cast<std::string *>(userdata) = val;
    }
  }
  return total;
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

  bool upload_resumable(const std::string &init_url, const std::string &bearer,
                        const std::string &metadata_json,
                        const std::string &file_content_type,
                        const std::string &file_path, long &out_code,
                        std::string &out_resp, std::string &out_err) override {
    out_code = 0;
    out_resp.clear();
    if (!ensure_curl_ready()) {
      out_err = "libcurl init failed";
      return false;
    }

    struct stat st {};
    if (::stat(file_path.c_str(), &st) != 0 || st.st_size <= 0) {
      out_err = "Save archive is empty or unreadable";
      return false;
    }
    const auto file_size = static_cast<curl_off_t>(st.st_size);

    // Step 1: Initiate Google Drive resumable upload session.
    std::string session_uri;
    {
      CURL *curl = curl_easy_init();
      if (!curl) {
        out_err = "curl_easy_init failed";
        return false;
      }
      setup_curl_common(curl);
      curl_easy_setopt(curl, CURLOPT_URL, init_url.c_str());
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, metadata_json.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE,
                       static_cast<curl_off_t>(metadata_json.size()));
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out_resp);
      curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_capture_location);
      curl_easy_setopt(curl, CURLOPT_HEADERDATA, &session_uri);

      struct curl_slist *headers = nullptr;
      if (!bearer.empty()) {
        std::string auth = "Authorization: Bearer " + bearer;
        headers = curl_slist_append(headers, auth.c_str());
      }
      headers = curl_slist_append(
          headers, "Content-Type: application/json; charset=UTF-8");
      std::string x_ct = "X-Upload-Content-Type: " + file_content_type;
      headers = curl_slist_append(headers, x_ct.c_str());
      std::string x_len =
          "X-Upload-Content-Length: " + std::to_string(st.st_size);
      headers = curl_slist_append(headers, x_len.c_str());
      curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

      const CURLcode rc = curl_easy_perform(curl);
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out_code);
      curl_slist_free_all(headers);
      curl_easy_cleanup(curl);

      if (rc != CURLE_OK) {
        out_err = curl_easy_strerror(rc);
        return false;
      }
      if (out_code != 200 || session_uri.empty()) {
        if (session_uri.empty() && out_code == 200)
          out_err = "Missing resumable upload Location header";
        return out_code != 200; // Let caller format HTTP error response
      }
    }

    // Step 2: Stream file directly from disk via PUT (zero full-file RAM copy).
    FILE *f = std::fopen(file_path.c_str(), "rb");
    if (!f) {
      out_err = "Failed to open archive for streaming upload";
      return false;
    }
    CURL *curl = curl_easy_init();
    if (!curl) {
      std::fclose(f);
      out_err = "curl_easy_init failed";
      return false;
    }
    out_resp.clear();
    setup_curl_common(curl);
    curl_easy_setopt(curl, CURLOPT_URL, session_uri.c_str());
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 1800L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, curl_read_file);
    curl_easy_setopt(curl, CURLOPT_READDATA, f);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, file_size);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_str);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out_resp);

    struct curl_slist *headers = nullptr;
    std::string ct = "Content-Type: " + file_content_type;
    headers = curl_slist_append(headers, ct.c_str());
    headers = curl_slist_append(headers, "Expect:");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    const CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &out_code);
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
