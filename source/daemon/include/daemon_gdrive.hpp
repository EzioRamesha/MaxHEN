#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace max::daemon {
class SaveDataStore;
}

namespace max::daemon::gdrive {

/** HTTP transport result shared across HttpClient operations. */
struct HttpResponse {
  long status = 0;
  std::string body;
  std::string error;
};

/**
 * Extracts the upload session URI from an HTTP response header line
 * (case-insensitive "Location:" match with whitespace/CRLF trimming).
 * Returns empty string if the line is not a non-empty Location header.
 */
std::string parse_resumable_location(const std::string &header_line);

/**
 * Seam separating Google Drive OAuth/sync logic from HTTP transport.
 * Satisfied by CurlHttpAdapter in production and an in-memory adapter in tests.
 */
class HttpClient {
public:
  virtual ~HttpClient() = default;
  virtual bool request(const std::string &method, const std::string &url,
                       const std::string &bearer,
                       const std::string &content_type, const std::string &body,
                       HttpResponse &out) = 0;
  virtual bool download_to_file(const std::string &url,
                                const std::string &bearer,
                                const std::string &dest_path,
                                HttpResponse &out) = 0;
  virtual bool download_to_file_ex(
      const std::string &url, const std::string &bearer,
      const std::string &dest_path,
      const std::function<bool()> &should_stop,
      const std::function<void(uint64_t, uint64_t)> &on_prog,
      HttpResponse &out) {
    (void)should_stop;
    (void)on_prog;
    return download_to_file(url, bearer, dest_path, out);
  }
  virtual bool upload_resumable(const std::string &method,
                                const std::string &init_url,
                                const std::string &bearer,
                                const std::string &metadata_json,
                                const std::string &file_content_type,
                                const std::string &file_path,
                                HttpResponse &out) = 0;
};

/** Production CurlHttpAdapter (returns nullptr when built without libcurl). */
HttpClient *default_curl_http_client();

/** Overrides the HTTP adapter (pass nullptr to restore default CurlHttpAdapter). */
void set_http_client(HttpClient *client);

/** Overrides the root directory for gdrive_config.json, gdrive_token.json, and tmp/. */
void set_data_root(const std::string &data_root);

/** Overrides config/token root and temp archive root independently. */
void set_roots(const std::string &data_root, const std::string &tmp_root);

/** Global download speed limit in bytes/sec for dlqueue (0 = unlimited). */
inline std::atomic<uint64_t> &dlqueue_max_recv_speed_bps_ref() noexcept {
  static std::atomic<uint64_t> bps{0};
  return bps;
}
inline void set_dlqueue_max_recv_speed_bps(uint64_t bps) noexcept {
  dlqueue_max_recv_speed_bps_ref().store(bps, std::memory_order_release);
}
inline uint64_t dlqueue_max_recv_speed_bps() noexcept {
  return dlqueue_max_recv_speed_bps_ref().load(std::memory_order_acquire);
}

/** Runs one delta-sync pass against `store`, returning the number of uploaded saves. */
int run_delta_sync_pass(const SaveDataStore &store);

/** Returns JSON describing Google Drive configuration, auth state, and active device-flow prompt. */
std::string status_json();

/** Saves the user's own Google Cloud OAuth2 Client ID & Secret locally. */
bool save_config(const std::string &client_id, const std::string &client_secret,
                 std::string &out_msg);

/** Enables/disables automatic background sync of all game saves to Google Drive (default 10 min). */
bool set_auto_sync(bool enabled, int interval_min, std::string &out_msg);

/** Starts Google OAuth2 Device Authorization Flow (scope: drive.file) and polls in the background. */
bool start_device_auth(std::string &out_json, std::string &out_err);

/** Disconnects Google Drive by deleting the locally stored OAuth2 tokens. */
bool disconnect(std::string &out_msg);

/** Lists save backup .tar files inside the user's MaxHEN_Saves Google Drive folder as JSON. */
bool list_backups_json(std::string &out_json, std::string &out_err);

/** Archives `src_dir` to a .tar file and uploads it to MaxHEN_Saves on Google Drive. */
bool backup_dir(const std::string &src_dir, const std::string &archive_name,
                std::string &out_msg);

/** Downloads `file_id` from Google Drive and restores it into `dest_dir` (making a safety backup first). */
bool restore_backup(const std::string &file_id, const std::string &dest_dir,
                    std::string &out_msg);

} // namespace max::daemon::gdrive
