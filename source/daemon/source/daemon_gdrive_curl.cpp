#include "daemon_gdrive.hpp"

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL

#include <curl/curl.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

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

  bool download_to_file_ex(
      const std::string &url, const std::string &bearer,
      const std::string &dest_path,
      const std::function<bool()> &should_stop,
      const std::function<void(uint64_t, uint64_t)> &on_prog,
      HttpResponse &out) override {
    out = {};
    struct stat pst {};
    uint64_t existing = 0;
    if (::stat(dest_path.c_str(), &pst) == 0 && pst.st_size > 0)
      existing = static_cast<uint64_t>(pst.st_size);

    // Fast multi-connection Range download for fresh >= 8 MB HTTPS files when supported.
    if (existing == 0 && bearer.empty()) {
      CURL *hcurl = create_curl_handle(url, 15L, out);
      if (hcurl) {
        bool accept_ranges = false;
        curl_easy_setopt(hcurl, CURLOPT_NOBODY, 1L);
        curl_easy_setopt(
            hcurl, CURLOPT_HEADERFUNCTION,
            +[](char *buf, size_t size, size_t nitems, void *userdata) -> size_t {
              const size_t total = size * nitems;
              std::string line(buf, total);
              for (char &c : line)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
              if (line.rfind("accept-ranges:", 0) == 0 &&
                  line.find("bytes") != std::string::npos) {
                *static_cast<bool *>(userdata) = true;
              }
              return total;
            });
        curl_easy_setopt(hcurl, CURLOPT_HEADERDATA, &accept_ranges);
        const CURLcode hrc = curl_easy_perform(hcurl);
        long hcode = 0;
        curl_off_t clen = -1;
        curl_easy_getinfo(hcurl, CURLINFO_RESPONSE_CODE, &hcode);
        curl_easy_getinfo(hcurl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &clen);
        curl_easy_cleanup(hcurl);

        if (hrc == CURLE_OK && hcode >= 200 && hcode < 300 && accept_ranges &&
            clen >= 8 * 1024 * 1024) {
          const uint64_t total_sz = static_cast<uint64_t>(clen);
          const int fd = ::open(dest_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0666);
          if (fd >= 0) {
            if (::ftruncate(fd, static_cast<off_t>(total_sz)) == 0) {
              constexpr int kConns = 4;
              std::atomic<uint64_t> done_bytes{0};
              std::atomic<bool> failed{false};
              std::atomic<bool> aborted{false};
              std::mutex err_mu;
              std::string first_err;
              auto last_emit = std::chrono::steady_clock::now();
              std::mutex prog_mu;

              std::vector<std::thread> workers;
              workers.reserve(kConns);
              const uint64_t chunk = total_sz / kConns;
              for (int i = 0; i < kConns; ++i) {
                const uint64_t rstart = static_cast<uint64_t>(i) * chunk;
                const uint64_t rend =
                    (i == kConns - 1) ? (total_sz - 1) : (rstart + chunk - 1);
                workers.emplace_back([&, rstart, rend]() {
                  struct RangeCtx {
                    int fd;
                    uint64_t offset;
                    uint64_t end;
                    std::atomic<uint64_t> *done_bytes;
                    std::atomic<bool> *failed;
                    std::atomic<bool> *aborted;
                    const std::function<bool()> *should_stop;
                    const std::function<void(uint64_t, uint64_t)> *on_prog;
                    uint64_t total_sz;
                    std::chrono::steady_clock::time_point *last_emit;
                    std::mutex *prog_mu;
                  } ctx{fd,       rstart,  rend,        &done_bytes,
                        &failed,  &aborted, &should_stop, &on_prog,
                        total_sz, &last_emit, &prog_mu};

                  HttpResponse wout;
                  CURL *wcurl = create_curl_handle(url, 0L, wout);
                  if (!wcurl) {
                    failed.store(true);
                    return;
                  }
                  const std::string range_hdr =
                      std::to_string(rstart) + "-" + std::to_string(rend);
                  curl_easy_setopt(wcurl, CURLOPT_RANGE, range_hdr.c_str());
                  curl_easy_setopt(wcurl, CURLOPT_BUFFERSIZE, 512L * 1024L);
                  curl_easy_setopt(wcurl, CURLOPT_TCP_NODELAY, 1L);
                  curl_easy_setopt(wcurl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
                  curl_easy_setopt(wcurl, CURLOPT_LOW_SPEED_TIME, 60L);
                  curl_easy_setopt(wcurl, CURLOPT_WRITEFUNCTION,
                                   +[](void *ptr, size_t sz, size_t nmemb,
                                       void *ud) -> size_t {
                                     auto *c = static_cast<RangeCtx *>(ud);
                                     const size_t n = sz * nmemb;
                                     const ssize_t w = ::pwrite(
                                         c->fd, ptr, n,
                                         static_cast<off_t>(c->offset));
                                     if (w < 0 || static_cast<size_t>(w) != n)
                                       return 0;
                                     c->offset += n;
                                     const uint64_t cur =
                                         c->done_bytes->fetch_add(
                                             n, std::memory_order_relaxed) +
                                         n;
                                     if (*c->on_prog) {
                                       std::lock_guard<std::mutex> lk(*c->prog_mu);
                                       const auto now =
                                           std::chrono::steady_clock::now();
                                       if (now - *c->last_emit >=
                                           std::chrono::milliseconds(150)) {
                                         *c->last_emit = now;
                                         (*c->on_prog)(cur, c->total_sz);
                                       }
                                     }
                                     return n;
                                   });
                  curl_easy_setopt(wcurl, CURLOPT_WRITEDATA, &ctx);
                  curl_easy_setopt(wcurl, CURLOPT_NOPROGRESS, 0L);
                  curl_easy_setopt(
                      wcurl, CURLOPT_XFERINFOFUNCTION,
                      +[](void *ud, curl_off_t, curl_off_t, curl_off_t,
                          curl_off_t) -> int {
                        auto *c = static_cast<RangeCtx *>(ud);
                        if (c->failed->load(std::memory_order_relaxed) ||
                            (*c->should_stop && (*c->should_stop)())) {
                          c->aborted->store(true, std::memory_order_relaxed);
                          return 1;
                        }
                        return 0;
                      });
                  curl_easy_setopt(wcurl, CURLOPT_XFERINFODATA, &ctx);
                  const CURLcode wrc = curl_easy_perform(wcurl);
                  long wcode = 0;
                  curl_easy_getinfo(wcurl, CURLINFO_RESPONSE_CODE, &wcode);
                  curl_easy_cleanup(wcurl);
                  if (wrc != CURLE_OK || (wcode != 206 && wcode != 200)) {
                    failed.store(true);
                    std::lock_guard<std::mutex> lk(err_mu);
                    if (first_err.empty()) {
                      first_err = wrc != CURLE_OK
                                      ? curl_easy_strerror(wrc)
                                      : ("HTTP " + std::to_string(wcode));
                    }
                  }
                });
              }
              for (auto &w : workers)
                w.join();
              ::close(fd);
              if (!failed.load() && !aborted.load() &&
                  done_bytes.load() == total_sz) {
                if (on_prog)
                  on_prog(total_sz, total_sz);
                out.status = 206;
                return true;
              }
              if (aborted.load() || (should_stop && should_stop())) {
                (void)::unlink(dest_path.c_str());
                out.error = "Cancelled or paused";
                return false;
              }
              // Fall through to single-connection path if Range failed.
              (void)::unlink(dest_path.c_str());
              existing = 0;
            } else {
              ::close(fd);
            }
          }
        }
      }
    }

    // Single-connection path (supports pause/cancel, live progress, and Range resume).
    out = {};
    FILE *f = std::fopen(dest_path.c_str(), existing > 0 ? "r+b" : "wb");
    if (!f) {
      out.error = "Failed to open destination file for download";
      return false;
    }
    if (existing > 0)
      std::fseek(f, 0, SEEK_END);

    CURL *curl = create_curl_handle(url, 0L, out);
    if (!curl) {
      std::fclose(f);
      return false;
    }
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 512L * 1024L);
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
    if (existing > 0)
      curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE,
                       static_cast<curl_off_t>(existing));

    struct SingleCtx {
      FILE *f;
      uint64_t existing;
      bool checked_status;
      const std::function<bool()> *should_stop;
      const std::function<void(uint64_t, uint64_t)> *on_prog;
      std::chrono::steady_clock::time_point last_emit;
      CURL *curl;
    } sctx{f,
           existing,
           false,
           &should_stop,
           &on_prog,
           std::chrono::steady_clock::now(),
           curl};

    curl_easy_setopt(
        curl, CURLOPT_WRITEFUNCTION,
        +[](void *ptr, size_t size, size_t nmemb, void *ud) -> size_t {
          auto *c = static_cast<SingleCtx *>(ud);
          if (!c->checked_status) {
            c->checked_status = true;
            long code = 0;
            curl_easy_getinfo(c->curl, CURLINFO_RESPONSE_CODE, &code);
            if (c->existing > 0 && code == 200) {
              // Server ignored Range; restart from byte 0 cleanly.
              std::fseek(c->f, 0, SEEK_SET);
              (void)::ftruncate(::fileno(c->f), 0);
              c->existing = 0;
            }
          }
          return std::fwrite(ptr, size, nmemb, c->f);
        });
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(
        curl, CURLOPT_XFERINFOFUNCTION,
        +[](void *ud, curl_off_t dltotal, curl_off_t dlnow, curl_off_t,
            curl_off_t) -> int {
          auto *c = static_cast<SingleCtx *>(ud);
          if (*c->should_stop && (*c->should_stop)())
            return 1;
          if (*c->on_prog) {
            const auto now = std::chrono::steady_clock::now();
            if (now - c->last_emit >= std::chrono::milliseconds(150)) {
              c->last_emit = now;
              const uint64_t done =
                  c->existing +
                  (dlnow > 0 ? static_cast<uint64_t>(dlnow) : 0ULL);
              const uint64_t tot =
                  dltotal > 0
                      ? (c->existing + static_cast<uint64_t>(dltotal))
                      : 0ULL;
              (*c->on_prog)(done, tot);
            }
          }
          return 0;
        });
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &sctx);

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
