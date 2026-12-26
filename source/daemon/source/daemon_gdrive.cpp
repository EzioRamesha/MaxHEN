#include "daemon_gdrive.hpp"

#include "http_codec.hpp"
#include "max_cjson.hpp"
#include "max_thread.hpp"
#include "save_data_store.hpp"
#include <max/fs.h>
#include <max/log.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace max::daemon::gdrive {
namespace {

#ifndef MAXHEN_GDRIVE_CLIENT_ID
#define MAXHEN_GDRIVE_CLIENT_ID ""
#endif
#ifndef MAXHEN_GDRIVE_CLIENT_SECRET
#define MAXHEN_GDRIVE_CLIENT_SECRET ""
#endif

constexpr const char *kDriveScope =
    "https://www.googleapis.com/auth/drive.file";
constexpr const char *kFolderName = "MaxHEN_Saves";

struct DriveState {
  std::mutex mu;
  bool loaded = false;
  std::string data_root = "/data/MaxHEN";
  std::string tmp_root = "/data/MaxHEN/tmp";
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
  bool syncing = false;
  int sync_done = 0;
  int sync_total = 0;
  std::string sync_current;
  int last_sync_uploaded = 0;
  int last_sync_failed = 0;
  std::map<std::string, uint64_t> last_dir_sig;
} g_drive;

std::atomic<HttpClient *> g_http_client{nullptr};
std::mutex g_tar_io_mu;

std::string config_path_locked() {
  return g_drive.data_root + "/gdrive_config.json";
}

std::string token_path_locked() {
  return g_drive.data_root + "/gdrive_token.json";
}

std::string tmp_dir_locked() { return g_drive.tmp_root; }

void ensure_parent_dirs_for(const std::string &data_root,
                            const std::string &tmp_root) {
  (void)::mkdir(data_root.c_str(), 0777);
  (void)::mkdir(tmp_root.c_str(), 0777);
}

HttpClient *active_http_client() {
  if (HttpClient *injected = g_http_client.load(std::memory_order_acquire))
    return injected;
  return default_curl_http_client();
}

bool http_request(const std::string &method, const std::string &url,
                  const std::string &bearer, const std::string &content_type,
                  const std::string &body, long &out_code,
                  std::string &out_resp, std::string &out_err) {
  HttpClient *client = active_http_client();
  if (!client) {
    out_code = 0;
    out_resp.clear();
    out_err = "Google Drive HTTP transport unavailable";
    return false;
  }
  HttpResponse res;
  const bool ok = client->request(method, url, bearer, content_type, body, res);
  out_code = res.status;
  out_resp = std::move(res.body);
  out_err = std::move(res.error);
  return ok;
}

bool http_download_to_file(const std::string &url, const std::string &bearer,
                           const std::string &dest_path, long &out_code,
                           std::string &out_err) {
  HttpClient *client = active_http_client();
  if (!client) {
    out_code = 0;
    out_err = "Google Drive HTTP transport unavailable";
    return false;
  }
  HttpResponse res;
  const bool ok = client->download_to_file(url, bearer, dest_path, res);
  out_code = res.status;
  out_err = std::move(res.error);
  return ok;
}

bool http_upload_resumable(const std::string &method,
                           const std::string &init_url,
                           const std::string &bearer,
                           const std::string &metadata_json,
                           const std::string &file_content_type,
                           const std::string &file_path, long &out_code,
                           std::string &out_resp, std::string &out_err) {
  HttpClient *client = active_http_client();
  if (!client) {
    out_code = 0;
    out_resp.clear();
    out_err = "Google Drive HTTP transport unavailable";
    return false;
  }
  HttpResponse res;
  const bool ok = client->upload_resumable(method, init_url, bearer,
                                           metadata_json, file_content_type,
                                           file_path, res);
  out_code = res.status;
  out_resp = std::move(res.body);
  out_err = std::move(res.error);
  return ok;
}

bool read_file_str(const std::string &path, std::string &out) {
  FILE *f = std::fopen(path.c_str(), "rb");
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

bool write_file_str_locked(const std::string &path, const std::string &data) {
  ensure_parent_dirs_for(g_drive.data_root, g_drive.tmp_root);
  return write_file_atomic(path.c_str(), data.data(), data.size());
}

void load_locked() {
  if (g_drive.loaded)
    return;
  g_drive.loaded = true;

  std::string cfg_raw;
  if (read_file_str(config_path_locked(), cfg_raw)) {
    cJSON *root = cJSON_Parse(cfg_raw.c_str());
    if (root) {
      g_drive.client_id = max_cjson::string_item(root, "client_id", "");
      g_drive.client_secret = max_cjson::string_item(root, "client_secret", "");
      g_drive.auto_sync = max_cjson::bool_item(root, "auto_sync", false);
      g_drive.auto_sync_min =
          std::max(1, max_cjson::int_item(root, "auto_sync_min", 10));
      cJSON_Delete(root);
    }
  }
  if (g_drive.client_id.empty() && MAXHEN_GDRIVE_CLIENT_ID[0] != '\0')
    g_drive.client_id = MAXHEN_GDRIVE_CLIENT_ID;
  if (g_drive.client_secret.empty() && MAXHEN_GDRIVE_CLIENT_SECRET[0] != '\0')
    g_drive.client_secret = MAXHEN_GDRIVE_CLIENT_SECRET;

  std::string tok_raw;
  if (read_file_str(token_path_locked(), tok_raw)) {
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
  return write_file_str_locked(config_path_locked(), json);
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
  return write_file_str_locked(token_path_locked(), json);
}

void run_auto_sync_pass() {
  (void)run_delta_sync_pass(default_save_store());
}

void ensure_auto_sync_thread_locked() {
  if (g_drive.sync_thread_started || !default_curl_http_client())
    return;
  g_drive.sync_thread_started = true;
  (void)max::daemon::spawn_detached_with_stack([]() {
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
  });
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
      "client_id=" + http::url_encode(cid) +
      "&client_secret=" + http::url_encode(csec) +
      "&refresh_token=" + http::url_encode(rtok) +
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
    if (err_field == "invalid_grant") {
      std::lock_guard<std::mutex> lk(g_drive.mu);
      g_drive.access_token.clear();
      g_drive.refresh_token.clear();
      g_drive.expires_at = 0;
      g_drive.last_error =
          "Google session expired (invalid_grant) — please sign in again";
      (void)save_tokens_locked();
      out_err = g_drive.last_error;
      return false;
    }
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
  std::string cached_folder_id;
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    load_locked();
    cached_folder_id = g_drive.folder_id;
  }
  if (!cached_folder_id.empty()) {
    long code = 0;
    std::string resp;
    std::string url = "https://www.googleapis.com/drive/v3/files/" +
                      http::url_encode(cached_folder_id) + "?fields=id,trashed";
    if (http_request("GET", url, token, "", "", code, resp, out_err) &&
        code == 200) {
      cJSON *obj = cJSON_Parse(resp.c_str());
      const bool trashed = obj && max_cjson::bool_item(obj, "trashed", false);
      if (obj)
        cJSON_Delete(obj);
      if (!trashed) {
        out_folder_id = cached_folder_id;
        return true;
      }
    }
    std::lock_guard<std::mutex> lk(g_drive.mu);
    g_drive.folder_id.clear();
  }

  const std::string query =
      std::string("name='") + kFolderName +
      "' and mimeType='application/vnd.google-apps.folder' and trashed=false";
  const std::string search_url =
      "https://www.googleapis.com/drive/v3/files?q=" + http::url_encode(query) +
      "&fields=files(id,name)&pageSize=1";
  long code = 0;
  std::string resp;
  if (!http_request("GET", search_url, token, "", "", code, resp, out_err))
    return false;
  if (code == 200) {
    cJSON *root = cJSON_Parse(resp.c_str());
    cJSON *files =
        root ? cJSON_GetObjectItemCaseSensitive(root, "files") : nullptr;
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

  const std::string create_body =
      std::string("{\"name\":\"") + kFolderName +
      "\",\"mimeType\":\"application/vnd.google-apps.folder\"}";
  if (!http_request("POST",
                    "https://www.googleapis.com/drive/v3/files?fields=id",
                    token, "application/json", create_body, code, resp,
                    out_err)) {
    return false;
  }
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

} // namespace

std::string parse_resumable_location(const std::string &header_line) {
  if (header_line.size() < 9)
    return {};
  std::string prefix = header_line.substr(0, 9);
  for (char &c : prefix)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (prefix != "location:")
    return {};
  std::string val = header_line.substr(9);
  while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
    val.erase(val.begin());
  while (!val.empty() &&
         (val.back() == '\r' || val.back() == '\n' || val.back() == ' ' ||
          val.back() == '\t'))
    val.pop_back();
  return val;
}

void set_http_client(HttpClient *client) {
  g_http_client.store(client, std::memory_order_release);
}

void set_roots(const std::string &data_root, const std::string &tmp_root) {
  std::lock_guard<std::mutex> lk(g_drive.mu);
  g_drive.data_root = data_root.empty() ? "/data/MaxHEN" : data_root;
  g_drive.tmp_root =
      tmp_root.empty() ? (g_drive.data_root + "/tmp") : tmp_root;
  g_drive.loaded = false;
  g_drive.client_id.clear();
  g_drive.client_secret.clear();
  g_drive.access_token.clear();
  g_drive.refresh_token.clear();
  g_drive.expires_at = 0;
  g_drive.folder_id.clear();
  g_drive.polling = false;
  g_drive.user_code.clear();
  g_drive.verification_url.clear();
  g_drive.last_error.clear();
  g_drive.auto_sync = false;
  g_drive.auto_sync_min = 10;
  g_drive.last_sync_at = 0;
  g_drive.last_dir_sig.clear();
}

void set_data_root(const std::string &data_root) {
  set_roots(data_root, "");
}

int run_delta_sync_pass(const SaveDataStore &store) {
  std::vector<std::tuple<std::string, std::string, std::string, uint64_t>> todo;
  for (const auto &entry : store.list_saves()) {
    const uint64_t fp = SaveDataStore::fingerprint(entry.path);
    if (fp == 0)
      continue;
    std::lock_guard<std::mutex> lk(g_drive.mu);
    const std::string key =
        entry.uid + "/" + entry.subdir + "/" + entry.title_id;
    auto it = g_drive.last_dir_sig.find(key);
    if (it == g_drive.last_dir_sig.end() || it->second != fp) {
      todo.emplace_back(entry.path,
                        entry.title_id + "_" + entry.uid + "_auto.tar", key,
                        fp);
    }
  }

  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    g_drive.syncing = !todo.empty();
    g_drive.sync_done = 0;
    g_drive.sync_total = static_cast<int>(todo.size());
    g_drive.sync_current.clear();
  }
  int uploaded = 0;
  int failed = 0;
  for (const auto &[src, name, key, fp] : todo) {
    {
      std::lock_guard<std::mutex> lk(g_drive.mu);
      g_drive.sync_current = name;
    }
    std::string msg;
    if (backup_dir(src, name, msg)) {
      std::lock_guard<std::mutex> lk(g_drive.mu);
      g_drive.last_dir_sig[key] = fp;
      g_drive.last_sync_at = static_cast<int64_t>(std::time(nullptr));
      ++uploaded;
    } else {
      ++failed;
    }
    std::lock_guard<std::mutex> lk(g_drive.mu);
    ++g_drive.sync_done;
  }
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    g_drive.syncing = false;
    g_drive.sync_current.clear();
    if (!todo.empty()) {
      g_drive.last_sync_uploaded = uploaded;
      g_drive.last_sync_failed = failed;
      g_drive.last_sync_at = static_cast<int64_t>(std::time(nullptr));
    }
  }
  return uploaded;
}

std::string status_json() {
  std::lock_guard<std::mutex> lk(g_drive.mu);
  load_locked();
  ensure_auto_sync_thread_locked();
  const bool configured =
      !g_drive.client_id.empty() && !g_drive.client_secret.empty();
  const bool builtin_client =
      (MAXHEN_GDRIVE_CLIENT_ID[0] != '\0' &&
       MAXHEN_GDRIVE_CLIENT_SECRET[0] != '\0');
  const bool connected = configured && !g_drive.refresh_token.empty();
  return std::string("{\"ok\":true,\"configured\":") +
         (configured ? "true" : "false") +
         ",\"builtin_client\":" + (builtin_client ? "true" : "false") +
         ",\"connected\":" + (connected ? "true" : "false") +
         ",\"auto_sync\":" + (g_drive.auto_sync ? "true" : "false") +
         ",\"auto_sync_min\":" + std::to_string(g_drive.auto_sync_min) +
         ",\"last_sync_at\":" +
         std::to_string(static_cast<long long>(g_drive.last_sync_at)) +
         ",\"syncing\":" + (g_drive.syncing ? "true" : "false") +
         ",\"sync_done\":" + std::to_string(g_drive.sync_done) +
         ",\"sync_total\":" + std::to_string(g_drive.sync_total) +
         ",\"sync_current\":\"" + http::json_escape(g_drive.sync_current) +
         "\",\"last_sync_uploaded\":" + std::to_string(g_drive.last_sync_uploaded) +
         ",\"last_sync_failed\":" + std::to_string(g_drive.last_sync_failed) +
         ",\"polling\":" + (g_drive.polling ? "true" : "false") +
         ",\"client_id\":\"" + http::json_escape(g_drive.client_id) +
         "\",\"user_code\":\"" + http::json_escape(g_drive.user_code) +
         "\",\"verification_url\":\"" +
         http::json_escape(g_drive.verification_url) + "\",\"folder_id\":\"" +
         http::json_escape(g_drive.folder_id) + "\",\"error\":\"" +
         http::json_escape(g_drive.last_error) + "\"}";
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
    (void)::unlink(token_path_locked().c_str());
  }
  if (!save_config_locked()) {
    out_msg = "Failed to save " + config_path_locked();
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
  ensure_auto_sync_thread_locked();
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
  (void)::unlink(token_path_locked().c_str());
  out_msg = "Google Drive disconnected and local tokens deleted";
  return true;
}

bool start_device_auth(std::string &out_json, std::string &out_err) {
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

  const std::string form = "client_id=" + http::url_encode(cid) +
                           "&scope=" + http::url_encode(kDriveScope);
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
    ver_url = max_cjson::string_item(root, "verification_uri",
                                     "https://www.google.com/device");
  const int interval = std::max(5, max_cjson::int_item(root, "interval", 5));
  const int expires_in =
      std::max(60, max_cjson::int_item(root, "expires_in", 600));
  const std::string err_desc =
      max_cjson::string_item(root, "error_description", "");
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

  (void)max::daemon::spawn_detached_with_stack(
      [cid, csec, dev_code, interval, expires_in, gen]() {
    const int64_t deadline =
        static_cast<int64_t>(std::time(nullptr)) + expires_in;
    int sleep_sec = interval;
    while (static_cast<int64_t>(std::time(nullptr)) < deadline) {
      for (int s = 0; s < sleep_sec; ++s) {
        ::sleep(1);
        std::lock_guard<std::mutex> lk(g_drive.mu);
        if (g_drive.poll_gen != gen)
          return;
      }
      const std::string body =
          "client_id=" + http::url_encode(cid) +
          "&client_secret=" + http::url_encode(csec) +
          "&device_code=" + http::url_encode(dev_code) + "&grant_type=" +
          http::url_encode("urn:ietf:params:oauth:grant-type:device_code");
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
  });

  out_json = status_json();
  return true;
}

bool list_backups_json(std::string &out_json, std::string &out_err) {
  std::string token, folder_id;
  if (!ensure_access_token(token, out_err) ||
      !ensure_saves_folder(token, folder_id, out_err)) {
    return false;
  }
  const std::string q = "'" + folder_id + "' in parents and trashed=false";
  const std::string url =
      "https://www.googleapis.com/drive/v3/files?q=" + http::url_encode(q) +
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
}

std::string escape_drive_query_literal(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '\\' || c == '\'')
      out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

std::string find_existing_file_id(const std::string &token,
                                  const std::string &folder_id,
                                  const std::string &archive_name) {
  const std::string query =
      "name='" + escape_drive_query_literal(archive_name) + "' and '" +
      escape_drive_query_literal(folder_id) +
      "' in parents and trashed=false";
  const std::string search_url =
      "https://www.googleapis.com/drive/v3/files?q=" + http::url_encode(query) +
      "&fields=files(id,name)&pageSize=1&orderBy=modifiedTime%20desc";
  long code = 0;
  std::string resp;
  std::string err;
  if (!http_request("GET", search_url, token, "", "", code, resp, err) ||
      code != 200) {
    return "";
  }
  cJSON *root = cJSON_Parse(resp.c_str());
  cJSON *files =
      root ? cJSON_GetObjectItemCaseSensitive(root, "files") : nullptr;
  cJSON *first = (cJSON_IsArray(files) && cJSON_GetArraySize(files) > 0)
                     ? cJSON_GetArrayItem(files, 0)
                     : nullptr;
  const std::string fid = first ? max_cjson::string_item(first, "id", "") : "";
  if (root)
    cJSON_Delete(root);
  return fid;
}

bool backup_dir(const std::string &src_dir, const std::string &archive_name,
                std::string &out_msg) {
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

  static std::atomic<uint64_t> s_upload_seq{0};
  std::string data_root, tmp_root, tmp_tar;
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    data_root = g_drive.data_root;
    tmp_root = g_drive.tmp_root;
    tmp_tar = tmp_dir_locked() + "/gd_upload_" +
              std::to_string(s_upload_seq.fetch_add(1, std::memory_order_relaxed)) +
              ".tar";
  }

  uint64_t tar_size = 0;
  {
    std::lock_guard<std::mutex> tar_lk(g_tar_io_mu);
    ensure_parent_dirs_for(data_root, tmp_root);
    if (!SaveDataStore::archive_tar(src_dir, tmp_tar)) {
      (void)::unlink(tmp_tar.c_str());
      out_msg = "Failed to package save directory";
      return false;
    }
    struct stat tst {};
    if (::stat(tmp_tar.c_str(), &tst) == 0 && tst.st_size > 0)
      tar_size = static_cast<uint64_t>(tst.st_size);
  }

  const std::string existing_id =
      find_existing_file_id(token, folder_id, archive_name);
  const bool is_update = !existing_id.empty();
  const std::string method = is_update ? "PATCH" : "POST";
  const std::string init_url =
      is_update
          ? ("https://www.googleapis.com/upload/drive/v3/files/" +
             http::url_encode(existing_id) +
             "?uploadType=resumable&fields=id,name,size")
          : "https://www.googleapis.com/upload/drive/v3/"
            "files?uploadType=resumable&fields=id,name,size";
  const std::string meta =
      is_update ? ("{\"name\":\"" + http::json_escape(archive_name) + "\"}")
                : ("{\"name\":\"" + http::json_escape(archive_name) +
                   "\",\"parents\":[\"" + http::json_escape(folder_id) +
                   "\"]}");

  long code = 0;
  std::string resp;
  const bool req_ok = http_upload_resumable(
      method, init_url, token, meta, "application/x-tar", tmp_tar, code, resp,
      out_msg);
  (void)::unlink(tmp_tar.c_str());
  if (!req_ok) {
    LOG_ERROR("[gdrive] upload %s failed: %s", archive_name.c_str(),
              out_msg.c_str());
    return false;
  }
  if (code != 200 && code != 201) {
    std::string detail;
    if (!resp.empty()) {
      cJSON *err_root = cJSON_Parse(resp.c_str());
      cJSON *err_obj =
          err_root ? cJSON_GetObjectItemCaseSensitive(err_root, "error")
                   : nullptr;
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
  LOG_INFO("[gdrive] uploaded %s (%llu bytes) to folder %s",
           archive_name.c_str(), static_cast<unsigned long long>(tar_size),
           folder_id.c_str());
  out_msg = "Uploaded " + archive_name + " to Google Drive (" +
            std::to_string(tar_size) + " bytes)";
  return true;
}

bool restore_backup(const std::string &file_id, const std::string &dest_dir,
                    std::string &out_msg) {
  if (file_id.empty() || dest_dir.empty()) {
    out_msg = "Missing file_id or dest_dir";
    return false;
  }
  std::string token;
  if (!ensure_access_token(token, out_msg))
    return false;

  std::string data_root, tmp_root, tmp_tar, pre_restore_tar;
  {
    std::lock_guard<std::mutex> lk(g_drive.mu);
    data_root = g_drive.data_root;
    tmp_root = g_drive.tmp_root;
    tmp_tar = tmp_dir_locked() + "/gd_restore.tar";
    pre_restore_tar = tmp_dir_locked() + "/gd_pre_restore.tar";
  }

  std::lock_guard<std::mutex> tar_lk(g_tar_io_mu);
  ensure_parent_dirs_for(data_root, tmp_root);
  const std::string dl_url = "https://www.googleapis.com/drive/v3/files/" +
                             http::url_encode(file_id) + "?alt=media";
  long code = 0;
  if (!http_download_to_file(dl_url, token, tmp_tar, code, out_msg)) {
    (void)::unlink(tmp_tar.c_str());
    return false;
  }
  if (code != 200) {
    (void)::unlink(tmp_tar.c_str());
    out_msg =
        "Google Drive download failed (HTTP " + std::to_string(code) + ")";
    return false;
  }

  struct stat st {};
  if (::stat(dest_dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
    (void)SaveDataStore::archive_tar(dest_dir, pre_restore_tar);
  }

  const bool ok = SaveDataStore::extract_tar(tmp_tar, dest_dir);
  (void)::unlink(tmp_tar.c_str());
  if (!ok) {
    out_msg = "Failed to extract tar archive (corrupt or unsafe path)";
    return false;
  }

  out_msg = "Restored save from Google Drive to " + dest_dir;
  return true;
}

} // namespace max::daemon::gdrive
