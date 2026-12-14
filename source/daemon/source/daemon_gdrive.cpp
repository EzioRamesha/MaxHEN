#include "daemon_gdrive.hpp"

#include "max_cjson.hpp"
#include "save_data_store.hpp"
#include <max/log.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL
#include <curl/curl.h>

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
#endif

namespace max::daemon::gdrive {
namespace {

constexpr const char *kConfigPath = "/data/MaxHEN/gdrive_config.json";
constexpr const char *kTokenPath = "/data/MaxHEN/gdrive_token.json";
#ifndef MAXHEN_GDRIVE_CLIENT_ID
#define MAXHEN_GDRIVE_CLIENT_ID ""
#endif
#ifndef MAXHEN_GDRIVE_CLIENT_SECRET
#define MAXHEN_GDRIVE_CLIENT_SECRET ""
#endif
#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL
constexpr const char *kTmpTarUpload = "/data/MaxHEN/tmp/gd_upload.tar";
constexpr const char *kTmpTarRestore = "/data/MaxHEN/tmp/gd_restore.tar";
constexpr const char *kDriveScope = "https://www.googleapis.com/auth/drive.file";
constexpr const char *kFolderName = "MaxHEN_Saves";
#endif

struct DriveState {
  std::mutex mu;
  bool loaded = false;
  std::string client_id;
  std::string client_secret;
  std::string access_token;
  std::string refresh_token;
  int64_t expires_at = 0;
  std::string folder_id;

  bool polling = false;
  uint64_t poll_gen = 0;
  std::string user_code;
  std::string verification_url;
  std::string last_error;

  bool auto_sync = false;
  int auto_sync_min = 10;
  int64_t last_sync_at = 0;
  bool sync_thread_started = false;
  std::map<std::string, uint64_t> last_dir_sig;
} g_drive;

std::string json_esc(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (c == '"')
      out += "\\\"";
    else if (c == '\\')
      out += "\\\\";
    else if (c == '\n')
      out += "\\n";
    else if (c == '\r')
      out += "\\r";
    else if (c == '\t')
      out += "\\t";
    else if (c < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", c);
      out += buf;
    } else {
      out += static_cast<char>(c);
    }
  }
  return out;
}

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL
std::string url_encode(const std::string &s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3);
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += static_cast<char>(c);
    } else {
      out += '%';
      out += kHex[(c >> 4) & 0xF];
      out += kHex[c & 0xF];
    }
  }
  return out;
}
#endif

void ensure_parent_dirs() {
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir("/data/MaxHEN/tmp", 0777);
}

bool read_file_str(const char *path, std::string &out) {
  FILE *f = std::fopen(path, "rb");
  if (!f)
    return false;
  std::fseek(f, 0, SEEK_END);
  long sz = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (sz < 0 || sz > 4 * 1024 * 1024) {
    std::fclose(f);
    return false;
  }
  out.resize(static_cast<size_t>(sz));
  if (sz > 0 && std::fread(out.data(), 1, static_cast<size_t>(sz), f) !=
                    static_cast<size_t>(sz)) {
    std::fclose(f);
    out.clear();
    return false;
  }
  std::fclose(f);
  return true;
}

bool write_file_str(const char *path, const std::string &data) {
  ensure_parent_dirs();
  std::string tmp = std::string(path) + ".tmp";
  FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f)
    return false;
  if (!data.empty() &&
      std::fwrite(data.data(), 1, data.size(), f) != data.size()) {
    std::fclose(f);
    (void)::unlink(tmp.c_str());
    return false;
  }
  std::fclose(f);
  return ::rename(tmp.c_str(), path) == 0;
}

void load_locked() {
  if (g_drive.loaded)
    return;
  g_drive.loaded = true;

  std::string cfg_raw;
  if (read_file_str(kConfigPath, cfg_raw)) {
    cJSON *root = cJSON_Parse(cfg_raw.c_str());
    if (root) {
      g_drive.client_id = max_cjson::string_item(root, "client_id", "");
      g_drive.client_secret = max_cjson::string_item(root, "client_secret", "");
      g_drive.auto_sync = max_cjson::bool_item(root, "auto_sync", false);
      g_drive.auto_sync_min = std::max(1, max_cjson::int_item(root, "auto_sync_min", 10));
      cJSON_Delete(root);
    }
  }
  if (g_drive.client_id.empty() && MAXHEN_GDRIVE_CLIENT_ID[0] != '\0')
    g_drive.client_id = MAXHEN_GDRIVE_CLIENT_ID;
  if (g_drive.client_secret.empty() && MAXHEN_GDRIVE_CLIENT_SECRET[0] != '\0')
    g_drive.client_secret = MAXHEN_GDRIVE_CLIENT_SECRET;

  std::string tok_raw;
  if (read_file_str(kTokenPath, tok_raw)) {
    cJSON *root = cJSON_Parse(tok_raw.c_str());
    if (root) {
      g_drive.access_token = max_cjson::string_item(root, "access_token", "");
      g_drive.refresh_token = max_cjson::string_item(root, "refresh_token", "");
      const cJSON *exp = cJSON_GetObjectItemCaseSensitive(root, "expires_at");
      if (cJSON_IsNumber(exp))
        g_drive.expires_at = static_cast<int64_t>(exp->valuedouble);
      g_drive.folder_id = max_cjson::string_item(root, "folder_id", "");
      cJSON_Delete(root);
    }
  }
}

bool save_config_locked() {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return false;
  cJSON_AddStringToObject(root, "client_id", g_drive.client_id.c_str());
  cJSON_AddStringToObject(root, "client_secret", g_drive.client_secret.c_str());
  cJSON_AddBoolToObject(root, "auto_sync", g_drive.auto_sync);
  cJSON_AddNumberToObject(root, "auto_sync_min", g_drive.auto_sync_min);
  char *printed = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!printed)
    return false;
  std::string json(printed);
  cJSON_free(printed);
  return write_file_str(kConfigPath, json);
}

std::atomic<HttpClient *> g_http_client{nullptr};

#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL

void run_auto_sync_pass() {
  std::vector<std::tuple<std::string, std::string, std::string, uint64_t>> todo;
  for (const auto &entry : default_save_store().list_saves()) {
    const uint64_t fp = SaveDataStore::fingerprint(entry.path);
    if (fp == 0)
      continue;
    std::lock_guard<std::mutex> lk(g_drive.mu);
    const std::string key = entry.uid + "/" + entry.subdir + "/" + entry.title_id;
    auto it = g_drive.last_dir_sig.find(key);
    if (it == g_drive.last_dir_sig.end() || it->second != fp) {
      todo.emplace_back(entry.path,
                        entry.title_id + "_" + entry.uid + "_auto.tar", key, fp);
    }
  }

  for (const auto &[src, name, key, fp] : todo) {
    std::string msg;
    if (backup_dir(src, name, msg)) {
      std::lock_guard<std::mutex> lk(g_drive.mu);
      g_drive.last_dir_sig[key] = fp;
      g_drive.last_sync_at = static_cast<int64_t>(std::time(nullptr));
    }
  }
}

void ensure_auto_sync_thread_locked() {
  if (g_drive.sync_thread_started)
    return;
  g_drive.sync_thread_started = true;
  std::thread([]() {
    int elapsed = 0;
    for (;;) {
      ::sleep(5);
      bool should_run = false;
      {
        std::lock_guard<std::mutex> lk(g_drive.mu);
        load_locked();
        const bool connected = !g_drive.client_id.empty() &&
                               !g_drive.client_secret.empty() &&
                               !g_drive.refresh_token.empty();
        if (g_drive.auto_sync && connected) {
          elapsed += 5;
          if (elapsed >= g_drive.auto_sync_min * 60) {
            elapsed = 0;
            should_run = true;
          }
        } else {
          elapsed = 0;
        }
      }
      if (should_run)
        run_auto_sync_pass();
    }
  }).detach();
}

bool save_tokens_locked() {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return false;
  cJSON_AddStringToObject(root, "access_token", g_drive.access_token.c_str());
  cJSON_AddStringToObject(root, "refresh_token", g_drive.refresh_token.c_str());
  cJSON_AddNumberToObject(root, "expires_at",
                          static_cast<double>(g_drive.expires_at));
  cJSON_AddStringToObject(root, "folder_id", g_drive.folder_id.c_str());
  char *printed = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  if (!printed)
    return false;
  std::string json(printed);
  cJSON_free(printed);
  return write_file_str(kTokenPath, json);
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

bool http_request(const std::string &method, const std::string &url,
                  const std::string &bearer, const std::string &content_type,
                  const std::string &body, long &out_code,
                  std::string &out_resp, std::string &out_err) {
  if (HttpClient *injected = g_http_client.load(std::memory_order_acquire)) {
    return injected->request(method, url, bearer, content_type, body, out_code,
                             out_resp, out_err);
  }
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

bool http_download_to_file(const std::string &url, const std::string &bearer,
                           const char *dest_path, long &out_code,
                           std::string &out_err) {
  out_code = 0;
  if (!ensure_curl_ready()) {
    out_err = "libcurl init failed";
    return false;
  }
  FILE *f = std::fopen(dest_path, "wb");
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

bool ensure_access_token(std::string &out_token, std::string &out_err) {
  std::string cid, csec, rtok, atok;
  int64_t exp = 0;
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    load_locked();
    cid = g_drive.client_id;
    csec = g_drive.client_secret;
    rtok = g_drive.refresh_token;
    atok = g_drive.access_token;
    exp = g_drive.expires_at;
  }
  if (cid.empty() || csec.empty()) {
    out_err = "Google Drive Client ID & Secret not configured";
    return false;
  }
  if (rtok.empty()) {
    out_err = "Google Drive not connected";
    return false;
  }
  const int64_t now = static_cast<int64_t>(std::time(nullptr));
  if (!atok.empty() && exp > now + 60) {
    out_token = atok;
    return true;
  }

  const std::string form =
      "client_id=" + url_encode(cid) +
      "&client_secret=" + url_encode(csec) +
      "&refresh_token=" + url_encode(rtok) +
      "&grant_type=refresh_token";
  long code = 0;
  std::string resp;
  if (!http_request("POST", "https://oauth2.googleapis.com/token", "",
                    "application/x-www-form-urlencoded", form, code, resp,
                    out_err)) {
    return false;
  }
  cJSON *root = cJSON_Parse(resp.c_str());
  if (!root) {
    out_err = "Invalid token refresh response";
    return false;
  }
  const std::string new_tok = max_cjson::string_item(root, "access_token", "");
  const int expires_in = max_cjson::int_item(root, "expires_in", 3600);
  const std::string err_field = max_cjson::string_item(root, "error", "");
  cJSON_Delete(root);
  if (code != 200 || new_tok.empty()) {
    out_err = err_field.empty() ? ("Token refresh HTTP " + std::to_string(code))
                                : ("Token refresh: " + err_field);
    return false;
  }

  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    g_drive.access_token = new_tok;
    g_drive.expires_at = static_cast<int64_t>(std::time(nullptr)) + expires_in;
    g_drive.last_error.clear();
    (void)save_tokens_locked();
  }
  out_token = new_tok;
  return true;
}

bool ensure_saves_folder(const std::string &token, std::string &out_folder_id,
                         std::string &out_err) {
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    load_locked();
    if (!g_drive.folder_id.empty()) {
      // Verify it still exists (not trashed)
      long code = 0;
      std::string resp;
      std::string url = "https://www.googleapis.com/drive/v3/files/" +
                        url_encode(g_drive.folder_id) + "?fields=id,trashed";
      if (http_request("GET", url, token, "", "", code, resp, out_err) &&
          code == 200) {
        cJSON *obj = cJSON_Parse(resp.c_str());
        const bool trashed = obj && max_cjson::bool_item(obj, "trashed", false);
        if (obj)
          cJSON_Delete(obj);
        if (!trashed) {
          out_folder_id = g_drive.folder_id;
          return true;
        }
      }
      g_drive.folder_id.clear();
    }
  }

  // Search for existing MaxHEN_Saves folder
  const std::string query =
      std::string("name='") + kFolderName +
      "' and mimeType='application/vnd.google-apps.folder' and trashed=false";
  const std::string search_url =
      "https://www.googleapis.com/drive/v3/files?q=" + url_encode(query) +
      "&fields=files(id,name)&pageSize=1";
  long code = 0;
  std::string resp;
  if (!http_request("GET", search_url, token, "", "", code, resp, out_err))
    return false;
  if (code == 200) {
    cJSON *root = cJSON_Parse(resp.c_str());
    cJSON *files = root ? cJSON_GetObjectItemCaseSensitive(root, "files") : nullptr;
    cJSON *first = (cJSON_IsArray(files) && cJSON_GetArraySize(files) > 0)
                       ? cJSON_GetArrayItem(files, 0)
                       : nullptr;
    const std::string fid = first ? max_cjson::string_item(first, "id", "") : "";
    if (root)
      cJSON_Delete(root);
    if (!fid.empty()) {
      std::lock_guard<std::mutex> lk(g_drive.mu);
      g_drive.folder_id = fid;
      (void)save_tokens_locked();
      out_folder_id = fid;
      return true;
    }
  }

  // Create MaxHEN_Saves folder
  const std::string create_body =
      std::string("{\"name\":\"") + kFolderName +
      "\",\"mimeType\":\"application/vnd.google-apps.folder\"}";
  if (!http_request("POST", "https://www.googleapis.com/drive/v3/files?fields=id",
                    token, "application/json", create_body, code, resp, out_err))
    return false;
  cJSON *created = cJSON_Parse(resp.c_str());
  const std::string new_id =
      created ? max_cjson::string_item(created, "id", "") : "";
  if (created)
    cJSON_Delete(created);
  if (code != 200 || new_id.empty()) {
    out_err = "Failed to create MaxHEN_Saves folder (HTTP " +
              std::to_string(code) + ")";
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    g_drive.folder_id = new_id;
    (void)save_tokens_locked();
  }
  out_folder_id = new_id;
  return true;
}

// TAR archiving and extraction delegated to SaveDataStore.
bool create_tar_from_dir(const std::string &src_dir, const char *tar_path) {
  ensure_parent_dirs();
  return SaveDataStore::archive_tar(src_dir, tar_path ? tar_path : "");
}

bool extract_tar_to_dir(const char *tar_path, const std::string &dest_dir,
                        std::string &out_err) {
  if (!SaveDataStore::extract_tar(tar_path ? tar_path : "", dest_dir)) {
    out_err = "Failed to extract tar archive (corrupt or unsafe path)";
    return false;
  }
  return true;
}

#endif // MAX_DAEMON_HAS_CURL

} // namespace

void set_http_client(HttpClient *client) {
  g_http_client.store(client, std::memory_order_release);
}

std::string status_json() {
  std::lock_guard<std::mutex> lk(g_drive.mu);
  load_locked();
#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL
  ensure_auto_sync_thread_locked();
#endif
  const bool configured =
      !g_drive.client_id.empty() && !g_drive.client_secret.empty();
  const bool builtin_client =
      (MAXHEN_GDRIVE_CLIENT_ID[0] != '\0' && MAXHEN_GDRIVE_CLIENT_SECRET[0] != '\0');
  const bool connected = configured && !g_drive.refresh_token.empty();
  return std::string("{\"ok\":true,\"configured\":") +
         (configured ? "true" : "false") +
         ",\"builtin_client\":" + (builtin_client ? "true" : "false") +
         ",\"connected\":" + (connected ? "true" : "false") +
         ",\"auto_sync\":" + (g_drive.auto_sync ? "true" : "false") +
         ",\"auto_sync_min\":" + std::to_string(g_drive.auto_sync_min) +
         ",\"last_sync_at\":" + std::to_string(static_cast<long long>(g_drive.last_sync_at)) +
         ",\"polling\":" + (g_drive.polling ? "true" : "false") +
         ",\"client_id\":\"" + json_esc(g_drive.client_id) +
         "\",\"user_code\":\"" + json_esc(g_drive.user_code) +
         "\",\"verification_url\":\"" + json_esc(g_drive.verification_url) +
         "\",\"folder_id\":\"" + json_esc(g_drive.folder_id) +
         "\",\"error\":\"" + json_esc(g_drive.last_error) + "\"}";
}

bool save_config(const std::string &client_id, const std::string &client_secret,
                 std::string &out_msg) {
  if (client_id.empty() || client_secret.empty()) {
    out_msg = "Client ID and Client Secret are required";
    return false;
  }
  std::lock_guard<std::mutex> lk(g_drive.mu);
  load_locked();
  const bool changed = (g_drive.client_id != client_id);
  g_drive.client_id = client_id;
  g_drive.client_secret = client_secret;
  g_drive.last_error.clear();
  if (changed) {
    g_drive.access_token.clear();
    g_drive.refresh_token.clear();
    g_drive.expires_at = 0;
    g_drive.folder_id.clear();
    (void)::unlink(kTokenPath);
  }
  if (!save_config_locked()) {
    out_msg = "Failed to save /data/MaxHEN/gdrive_config.json";
    return false;
  }
  out_msg = "Google Drive OAuth credentials saved locally";
  return true;
}

bool set_auto_sync(bool enabled, int interval_min, std::string &out_msg) {
  std::lock_guard<std::mutex> lk(g_drive.mu);
  load_locked();
  g_drive.auto_sync = enabled;
  g_drive.auto_sync_min = std::max(1, interval_min);
#if defined(MAX_DAEMON_HAS_CURL) && MAX_DAEMON_HAS_CURL
  ensure_auto_sync_thread_locked();
#endif
  if (!save_config_locked()) {
    out_msg = "Failed to save auto-sync setting";
    return false;
  }
  out_msg = enabled ? ("Google Drive auto-sync enabled (every " +
                       std::to_string(g_drive.auto_sync_min) + " min)")
                    : "Google Drive auto-sync disabled";
  return true;
}

bool disconnect(std::string &out_msg) {
  std::lock_guard<std::mutex> lk(g_drive.mu);
  load_locked();
  ++g_drive.poll_gen;
  g_drive.polling = false;
  g_drive.access_token.clear();
  g_drive.refresh_token.clear();
  g_drive.expires_at = 0;
  g_drive.folder_id.clear();
  g_drive.user_code.clear();
  g_drive.verification_url.clear();
  g_drive.last_error.clear();
  (void)::unlink(kTokenPath);
  out_msg = "Google Drive disconnected and local tokens deleted";
  return true;
}

bool start_device_auth(std::string &out_json, std::string &out_err) {
#if !defined(MAX_DAEMON_HAS_CURL) || !MAX_DAEMON_HAS_CURL
  (void)out_json;
  out_err = "Google Drive OAuth requires PS5 build with libcurl";
  return false;
#else
  std::string cid, csec;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    load_locked();
    cid = g_drive.client_id;
    csec = g_drive.client_secret;
    if (cid.empty() || csec.empty()) {
      out_err = "Save your own Google Cloud Client ID and Secret first";
      return false;
    }
    gen = ++g_drive.poll_gen;
    g_drive.polling = false;
    g_drive.user_code.clear();
    g_drive.verification_url.clear();
    g_drive.last_error.clear();
  }

  const std::string form =
      "client_id=" + url_encode(cid) + "&scope=" + url_encode(kDriveScope);
  long code = 0;
  std::string resp;
  if (!http_request("POST", "https://oauth2.googleapis.com/device/code", "",
                    "application/x-www-form-urlencoded", form, code, resp,
                    out_err)) {
    return false;
  }
  cJSON *root = cJSON_Parse(resp.c_str());
  if (!root) {
    out_err = "Invalid device/code response from Google";
    return false;
  }
  const std::string dev_code = max_cjson::string_item(root, "device_code", "");
  const std::string user_code = max_cjson::string_item(root, "user_code", "");
  std::string ver_url = max_cjson::string_item(root, "verification_url", "");
  if (ver_url.empty())
    ver_url = max_cjson::string_item(root, "verification_uri", "https://www.google.com/device");
  const int interval = std::max(5, max_cjson::int_item(root, "interval", 5));
  const int expires_in = std::max(60, max_cjson::int_item(root, "expires_in", 600));
  const std::string err_desc = max_cjson::string_item(root, "error_description", "");
  cJSON_Delete(root);

  if (code != 200 || dev_code.empty() || user_code.empty()) {
    out_err = err_desc.empty()
                  ? ("Google OAuth error HTTP " + std::to_string(code))
                  : err_desc;
    return false;
  }

  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    g_drive.polling = true;
    g_drive.user_code = user_code;
    g_drive.verification_url = ver_url;
  }

  std::thread([cid, csec, dev_code, interval, expires_in, gen]() {
    const int64_t deadline = static_cast<int64_t>(std::time(nullptr)) + expires_in;
    int sleep_sec = interval;
    while (static_cast<int64_t>(std::time(nullptr)) < deadline) {
      for (int s = 0; s < sleep_sec; ++s) {
        ::sleep(1);
        std::lock_guard<std::mutex> lk(g_drive.mu);
        if (g_drive.poll_gen != gen)
          return;
      }
      const std::string body =
          "client_id=" + url_encode(cid) +
          "&client_secret=" + url_encode(csec) +
          "&device_code=" + url_encode(dev_code) +
          "&grant_type=" + url_encode("urn:ietf:params:oauth:grant-type:device_code");
      long pcode = 0;
      std::string presp, perr;
      if (!http_request("POST", "https://oauth2.googleapis.com/token", "",
                        "application/x-www-form-urlencoded", body, pcode, presp,
                        perr)) {
        continue;
      }
      cJSON *tok = cJSON_Parse(presp.c_str());
      if (!tok)
        continue;
      const std::string at = max_cjson::string_item(tok, "access_token", "");
      const std::string rt = max_cjson::string_item(tok, "refresh_token", "");
      const int exp_in = max_cjson::int_item(tok, "expires_in", 3600);
      const std::string err = max_cjson::string_item(tok, "error", "");
      cJSON_Delete(tok);

      if (pcode == 200 && !at.empty()) {
        std::lock_guard<std::mutex> lk(g_drive.mu);
        if (g_drive.poll_gen != gen)
          return;
        g_drive.access_token = at;
        if (!rt.empty())
          g_drive.refresh_token = rt;
        g_drive.expires_at = static_cast<int64_t>(std::time(nullptr)) + exp_in;
        g_drive.polling = false;
        g_drive.user_code.clear();
        g_drive.verification_url.clear();
        g_drive.last_error.clear();
        (void)save_tokens_locked();
        return;
      }
      if (err == "slow_down") {
        sleep_sec += 5;
      } else if (err == "authorization_pending") {
        continue;
      } else if (!err.empty()) {
        std::lock_guard<std::mutex> lk(g_drive.mu);
        if (g_drive.poll_gen == gen) {
          g_drive.polling = false;
          g_drive.last_error = "OAuth error: " + err;
        }
        return;
      }
    }
    std::lock_guard<std::mutex> lk(g_drive.mu);
    if (g_drive.poll_gen == gen) {
      g_drive.polling = false;
      g_drive.last_error = "Device authorization timed out";
    }
  }).detach();

  out_json = status_json();
  return true;
#endif
}

bool list_backups_json(std::string &out_json, std::string &out_err) {
#if !defined(MAX_DAEMON_HAS_CURL) || !MAX_DAEMON_HAS_CURL
  (void)out_json;
  out_err = "Google Drive requires PS5 build with libcurl";
  return false;
#else
  std::string token, folder_id;
  if (!ensure_access_token(token, out_err) ||
      !ensure_saves_folder(token, folder_id, out_err)) {
    return false;
  }
  const std::string q = "'" + folder_id + "' in parents and trashed=false";
  const std::string url =
      "https://www.googleapis.com/drive/v3/files?q=" + url_encode(q) +
      "&fields=files(id,name,size,modifiedTime)&orderBy=modifiedTime%20desc&pageSize=100";
  long code = 0;
  std::string resp;
  if (!http_request("GET", url, token, "", "", code, resp, out_err))
    return false;
  if (code != 200) {
    out_err = "Drive list failed (HTTP " + std::to_string(code) + ")";
    return false;
  }
  out_json = resp;
  return true;
#endif
}

bool backup_dir(const std::string &src_dir, const std::string &archive_name,
                std::string &out_msg) {
#if !defined(MAX_DAEMON_HAS_CURL) || !MAX_DAEMON_HAS_CURL
  (void)src_dir;
  (void)archive_name;
  out_msg = "Google Drive requires PS5 build with libcurl";
  return false;
#else
  struct stat st {};
  if (::stat(src_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    out_msg = "Save directory not found: " + src_dir;
    return false;
  }
  std::string token, folder_id;
  if (!ensure_access_token(token, out_msg) ||
      !ensure_saves_folder(token, folder_id, out_msg)) {
    return false;
  }
  if (!create_tar_from_dir(src_dir, kTmpTarUpload)) {
    out_msg = "Failed to package save directory";
    return false;
  }
  std::string tar_bytes;
  const bool read_ok = read_file_str(kTmpTarUpload, tar_bytes);
  (void)::unlink(kTmpTarUpload);
  if (!read_ok || tar_bytes.empty()) {
    out_msg = "Save archive is empty or unreadable";
    return false;
  }

  const std::string boundary = "maxhen_gdrive_boundary_9080";
  const std::string meta =
      "{\"name\":\"" + json_esc(archive_name) + "\",\"parents\":[\"" +
      json_esc(folder_id) + "\"]}";
  std::string body;
  body.reserve(meta.size() + tar_bytes.size() + 256);
  body += "--" + boundary + "\r\nContent-Type: application/json; charset=UTF-8\r\n\r\n";
  body += meta + "\r\n";
  body += "--" + boundary + "\r\nContent-Type: application/x-tar\r\n\r\n";
  body += tar_bytes;
  body += "\r\n--" + boundary + "--\r\n";

  long code = 0;
  std::string resp;
  if (!http_request(
          "POST",
          "https://www.googleapis.com/upload/drive/v3/files?uploadType=multipart&fields=id,name,size",
          token, "multipart/related; boundary=" + boundary, body, code, resp,
          out_msg)) {
    LOG_ERROR("[gdrive] upload %s failed: %s", archive_name.c_str(),
              out_msg.c_str());
    return false;
  }
  if (code != 200) {
    std::string detail;
    if (!resp.empty()) {
      cJSON *err_root = cJSON_Parse(resp.c_str());
      cJSON *err_obj = err_root ? cJSON_GetObjectItemCaseSensitive(err_root, "error") : nullptr;
      detail = err_obj ? max_cjson::string_item(err_obj, "message", "") : "";
      if (err_root)
        cJSON_Delete(err_root);
    }
    LOG_ERROR("[gdrive] upload %s HTTP %ld: %s", archive_name.c_str(), code,
              resp.c_str());
    out_msg = "Google Drive upload failed (HTTP " + std::to_string(code) +
              (detail.empty() ? ")" : (": " + detail + ")"));
    return false;
  }
  LOG_INFO("[gdrive] uploaded %s (%zu bytes) to folder %s",
           archive_name.c_str(), tar_bytes.size(), folder_id.c_str());
  out_msg = "Uploaded " + archive_name + " to Google Drive (" +
            std::to_string(tar_bytes.size()) + " bytes)";
  return true;
#endif
}

bool restore_backup(const std::string &file_id, const std::string &dest_dir,
                    std::string &out_msg) {
#if !defined(MAX_DAEMON_HAS_CURL) || !MAX_DAEMON_HAS_CURL
  (void)file_id;
  (void)dest_dir;
  out_msg = "Google Drive requires PS5 build with libcurl";
  return false;
#else
  if (file_id.empty() || dest_dir.empty()) {
    out_msg = "Missing file_id or dest_dir";
    return false;
  }
  std::string token;
  if (!ensure_access_token(token, out_msg))
    return false;

  ensure_parent_dirs();
  const std::string dl_url = "https://www.googleapis.com/drive/v3/files/" +
                             url_encode(file_id) + "?alt=media";
  long code = 0;
  if (!http_download_to_file(dl_url, token, kTmpTarRestore, code, out_msg)) {
    (void)::unlink(kTmpTarRestore);
    return false;
  }
  if (code != 200) {
    (void)::unlink(kTmpTarRestore);
    out_msg = "Google Drive download failed (HTTP " + std::to_string(code) + ")";
    return false;
  }

  // Safety local backup before overwriting existing save
  struct stat st {};
  if (::stat(dest_dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
    (void)create_tar_from_dir(dest_dir, "/data/MaxHEN/tmp/gd_pre_restore.tar");
  }

  const bool ok = extract_tar_to_dir(kTmpTarRestore, dest_dir, out_msg);
  (void)::unlink(kTmpTarRestore);
  if (!ok)
    return false;

  out_msg = "Restored save from Google Drive to " + dest_dir;
  return true;
#endif
}

} // namespace max::daemon::gdrive
