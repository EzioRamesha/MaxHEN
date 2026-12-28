#include "daemon_gdrive.hpp"

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL

#include <curl/curl.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef __PROSPERO__
#include <dlfcn.h>
#endif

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

void keep_console_awake() {
#ifdef __PROSPERO__
  static std::once_flag once;
  static int (*fn_power_tick)(int) = nullptr;
  std::call_once(once, []() {
    fn_power_tick = reinterpret_cast<int (*)(int)>(
        ::dlsym(RTLD_DEFAULT, "sceKernelPowerTick"));
  });
  if (fn_power_tick)
    (void)fn_power_tick(0);
#endif
}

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

    // Fast sequential sliding-window multi-connection Range download (>= 8 MB remaining).
    if (bearer.empty()) {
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
        char *eff_url_c = nullptr;
        curl_easy_getinfo(hcurl, CURLINFO_RESPONSE_CODE, &hcode);
        curl_easy_getinfo(hcurl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &clen);
        curl_easy_getinfo(hcurl, CURLINFO_EFFECTIVE_URL, &eff_url_c);
        const std::string eff_url = eff_url_c ? eff_url_c : url;
        curl_easy_cleanup(hcurl);

        if (hrc == CURLE_OK && hcode >= 200 && hcode < 300 && accept_ranges &&
            clen > 0) {
          const uint64_t total_sz = static_cast<uint64_t>(clen);
          if (existing == total_sz) {
            if (on_prog)
              on_prog(total_sz, total_sz);
            out.status = 200;
            return true;
          }
          if (existing > total_sz)
            existing = 0;
          const uint64_t remaining = total_sz - existing;
          if (remaining >= 8ULL * 1024ULL * 1024ULL) {
            const int fd = ::open(
                dest_path.c_str(),
                existing > 0 ? (O_CREAT | O_WRONLY | O_APPEND)
                             : (O_CREAT | O_WRONLY | O_TRUNC),
                0666);
            if (fd >= 0) {
              constexpr uint64_t kChunkBytes = 4ULL * 1024ULL * 1024ULL;
              constexpr size_t kMaxBufferedChunks = 16; // 64 MB RAM cap
              const int n_conns =
                  remaining >= 256ULL * 1024ULL * 1024ULL ? 12 : 8;

              std::mutex win_mu;
              std::condition_variable win_cv;
              uint64_t next_claim = existing;
              uint64_t write_cursor = existing;
              std::map<uint64_t, std::vector<char>> ready_chunks;
              std::atomic<bool> failed{false};
              std::atomic<bool> aborted{false};
              std::atomic<uint64_t> active_bytes{existing};
              std::mutex err_mu;
              std::string first_err;
              auto last_emit = std::chrono::steady_clock::now();
              auto last_awake = last_emit;
              auto head_wait_since = last_emit;
              uint64_t last_head_cursor = write_cursor;
              bool hedged_head = false;

              auto flush_ready_locked = [&](std::unique_lock<std::mutex> &lk) {
                while (!failed.load(std::memory_order_relaxed) &&
                       !aborted.load(std::memory_order_relaxed)) {
                  auto it = ready_chunks.find(write_cursor);
                  if (it == ready_chunks.end())
                    break;
                  std::vector<char> data = std::move(it->second);
                  ready_chunks.erase(it);
                  const uint64_t adv = data.size();
                  lk.unlock();

                  // Write sequentially in up to 1 MiB blocks (avoids PS5 small-write bottleneck).
                  size_t off = 0;
                  bool w_ok = true;
                  while (off < data.size()) {
                    const size_t step =
                        std::min<size_t>(1024u * 1024u, data.size() - off);
                    const ssize_t w = ::write(fd, data.data() + off, step);
                    if (w <= 0) {
                      w_ok = false;
                      break;
                    }
                    off += static_cast<size_t>(w);
                  }

                  lk.lock();
                  if (!w_ok) {
                    failed.store(true);
                    std::lock_guard<std::mutex> elk(err_mu);
                    if (first_err.empty())
                      first_err = "Disk write failed";
                    break;
                  }
                  write_cursor += adv;
                  head_wait_since = std::chrono::steady_clock::now();
                  hedged_head = false;
                  win_cv.notify_all();
                }
              };

              std::vector<std::thread> workers;
              workers.reserve(n_conns);
              for (int i = 0; i < n_conns; ++i) {
                workers.emplace_back([&]() {
                  while (!failed.load(std::memory_order_relaxed) &&
                         !aborted.load(std::memory_order_relaxed)) {
                    if (should_stop && should_stop()) {
                      aborted.store(true);
                      win_cv.notify_all();
                      break;
                    }
                    uint64_t cstart = 0, cend = 0;
                    bool is_hedge = false;
                    {
                      std::unique_lock<std::mutex> lk(win_mu);
                      win_cv.wait(lk, [&]() {
                        if (failed.load(std::memory_order_relaxed) ||
                            aborted.load(std::memory_order_relaxed))
                          return true;
                        if (ready_chunks.size() < kMaxBufferedChunks &&
                            next_claim < total_sz)
                          return true;
                        // Allow hedging a stalled head chunk if later chunks are buffered.
                        const auto now = std::chrono::steady_clock::now();
                        if (!hedged_head && write_cursor < next_claim &&
                            !ready_chunks.empty() &&
                            ready_chunks.find(write_cursor) ==
                                ready_chunks.end() &&
                            now - head_wait_since >= std::chrono::seconds(8)) {
                          return true;
                        }
                        return next_claim >= total_sz && ready_chunks.empty();
                      });
                      if (failed.load(std::memory_order_relaxed) ||
                          aborted.load(std::memory_order_relaxed))
                        break;

                      const auto now = std::chrono::steady_clock::now();
                      if (write_cursor != last_head_cursor) {
                        last_head_cursor = write_cursor;
                        head_wait_since = now;
                        hedged_head = false;
                      }
                      if (!hedged_head && write_cursor < next_claim &&
                          !ready_chunks.empty() &&
                          ready_chunks.find(write_cursor) ==
                              ready_chunks.end() &&
                          now - head_wait_since >= std::chrono::seconds(8)) {
                        hedged_head = true;
                        is_hedge = true;
                        cstart = write_cursor;
                        cend = std::min(total_sz - 1,
                                        cstart + kChunkBytes - 1);
                      } else if (next_claim < total_sz &&
                                 ready_chunks.size() < kMaxBufferedChunks) {
                        cstart = next_claim;
                        cend = std::min(total_sz - 1,
                                        cstart + kChunkBytes - 1);
                        next_claim = cend + 1;
                      } else {
                        break;
                      }
                    }

                    const uint64_t expected_len = cend - cstart + 1;
                    std::vector<char> buf;
                    buf.reserve(static_cast<size_t>(expected_len));
                    bool chunk_ok = false;

                    for (int attempt = 0;
                         attempt < 3 && !chunk_ok &&
                         !failed.load(std::memory_order_relaxed) &&
                         !aborted.load(std::memory_order_relaxed);
                         ++attempt) {
                      buf.clear();
                      struct ChunkCtx {
                        std::vector<char> *buf;
                        std::atomic<uint64_t> *active_bytes;
                        std::atomic<bool> *failed;
                        std::atomic<bool> *aborted;
                        const std::function<bool()> *should_stop;
                        const std::function<void(uint64_t, uint64_t)> *on_prog;
                        uint64_t total_sz;
                        std::chrono::steady_clock::time_point *last_emit;
                        std::chrono::steady_clock::time_point *last_awake;
                        std::mutex *win_mu;
                        bool is_hedge;
                      } cctx{&buf,     &active_bytes, &failed,
                             &aborted, &should_stop,  &on_prog,
                             total_sz, &last_emit,    &last_awake,
                             &win_mu,  is_hedge};

                      HttpResponse wout;
                      CURL *wcurl = create_curl_handle(eff_url, 0L, wout);
                      if (!wcurl)
                        break;
                      const std::string rhdr =
                          std::to_string(cstart) + "-" + std::to_string(cend);
                      curl_easy_setopt(wcurl, CURLOPT_RANGE, rhdr.c_str());
                      curl_easy_setopt(wcurl, CURLOPT_BUFFERSIZE, 512L * 1024L);
                      curl_easy_setopt(wcurl, CURLOPT_TCP_NODELAY, 1L);
                      curl_easy_setopt(wcurl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
                      curl_easy_setopt(wcurl, CURLOPT_LOW_SPEED_TIME, 30L);
                      if (const uint64_t cap = dlqueue_max_recv_speed_bps(); cap > 0) {
                        const uint64_t per_worker = std::max<uint64_t>(16384u, cap / 4u);
                        curl_easy_setopt(wcurl, CURLOPT_MAX_RECV_SPEED_LARGE,
                                         static_cast<curl_off_t>(per_worker));
                      }
                      curl_easy_setopt(
                          wcurl, CURLOPT_WRITEFUNCTION,
                          +[](void *ptr, size_t sz, size_t nmemb,
                              void *ud) -> size_t {
                            auto *c = static_cast<ChunkCtx *>(ud);
                            const size_t n = sz * nmemb;
                            const char *cp = static_cast<const char *>(ptr);
                            c->buf->insert(c->buf->end(), cp, cp + n);
                            uint64_t cur =
                                c->active_bytes->load(std::memory_order_relaxed);
                            if (!c->is_hedge) {
                              cur = c->active_bytes->fetch_add(
                                        n, std::memory_order_relaxed) +
                                    n;
                            }
                            if (*c->on_prog) {
                              std::lock_guard<std::mutex> lk(*c->win_mu);
                              const auto now = std::chrono::steady_clock::now();
                              if (now - *c->last_emit >=
                                  std::chrono::milliseconds(150)) {
                                *c->last_emit = now;
                                (*c->on_prog)(std::min(cur, c->total_sz),
                                              c->total_sz);
                              }
                              if (now - *c->last_awake >=
                                  std::chrono::seconds(30)) {
                                *c->last_awake = now;
                                keep_console_awake();
                              }
                            }
                            return n;
                          });
                      curl_easy_setopt(wcurl, CURLOPT_WRITEDATA, &cctx);
                      curl_easy_setopt(wcurl, CURLOPT_NOPROGRESS, 0L);
                      curl_easy_setopt(
                          wcurl, CURLOPT_XFERINFOFUNCTION,
                          +[](void *ud, curl_off_t, curl_off_t, curl_off_t,
                              curl_off_t) -> int {
                            auto *c = static_cast<ChunkCtx *>(ud);
                            if (c->failed->load(std::memory_order_relaxed) ||
                                (*c->should_stop && (*c->should_stop)())) {
                              c->aborted->store(true, std::memory_order_relaxed);
                              return 1;
                            }
                            return 0;
                          });
                      curl_easy_setopt(wcurl, CURLOPT_XFERINFODATA, &cctx);
                      const CURLcode wrc = curl_easy_perform(wcurl);
                      long wcode = 0;
                      curl_easy_getinfo(wcurl, CURLINFO_RESPONSE_CODE, &wcode);
                      curl_easy_cleanup(wcurl);
                      if (wrc == CURLE_OK && (wcode == 206 || wcode == 200) &&
                          buf.size() == expected_len) {
                        chunk_ok = true;
                      } else if (!aborted.load(std::memory_order_relaxed)) {
                        if (!is_hedge && !buf.empty()) {
                          active_bytes.fetch_sub(buf.size(),
                                                 std::memory_order_relaxed);
                        }
                        if (wcode == 429 || wcode == 503)
                          std::this_thread::sleep_for(
                              std::chrono::milliseconds(400 * (attempt + 1)));
                      }
                    }

                    if (!chunk_ok) {
                      if (!aborted.load(std::memory_order_relaxed) &&
                          !is_hedge) {
                        failed.store(true);
                        std::lock_guard<std::mutex> elk(err_mu);
                        if (first_err.empty())
                          first_err = "Chunk transfer failed";
                        win_cv.notify_all();
                      }
                      break;
                    }

                    {
                      std::unique_lock<std::mutex> lk(win_mu);
                      if (cstart >= write_cursor &&
                          ready_chunks.find(cstart) == ready_chunks.end()) {
                        ready_chunks.emplace(cstart, std::move(buf));
                      }
                      flush_ready_locked(lk);
                    }
                  }
                });
              }

              for (auto &w : workers)
                w.join();
              ::close(fd);

              if (!failed.load() && !aborted.load() &&
                  write_cursor == total_sz) {
                if (on_prog)
                  on_prog(total_sz, total_sz);
                out.status = 206;
                return true;
              }
              if (aborted.load() || (should_stop && should_stop())) {
                // Keep contiguous partial file on disk so Pause -> Resume continues from write_cursor!
                out.error = "Paused or cancelled";
                return false;
              }
              if (write_cursor > existing) {
                // Contiguous progress was flushed to disk; resume from write_cursor on single path.
                existing = write_cursor;
              }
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
    if (const uint64_t cap = dlqueue_max_recv_speed_bps(); cap > 0) {
      curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE,
                       static_cast<curl_off_t>(cap));
    }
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
