/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * One-step GitHub release auto-updater for MaxHEN.
 */

#include "daemon_auto_updater.hpp"

#include <cJSON.hpp>
#include <max/elfldr_remote.h>
#include <max/fs.h>
#include <max/ipc_client.hpp>
#include <max/log.h>
#include <max/version.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace max::daemon::auto_updater {
namespace {

constexpr const char *kConfigPath = "/data/MaxHEN/auto_update.cfg";
constexpr const char *kStagedElfPath = "/data/MaxHEN/updates/MaxHEN.elf";
std::atomic<bool> g_update_in_progress{false};

std::string normalize_version(std::string v) {
  while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front())))
    v.erase(v.begin());
  while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back())))
    v.pop_back();
  if (!v.empty() && (v.front() == 'v' || v.front() == 'V'))
    v.erase(v.begin());
  const size_t dash = v.find('-');
  if (dash != std::string::npos)
    v.resize(dash);
  return v;
}

std::string build_json(bool ok, bool updated, bool applied,
                       const std::string &status, const std::string &current,
                       const std::string &latest, const std::string &message) {
  cJSON *root = cJSON_CreateObject();
  if (!root)
    return "{\"ok\":false,\"message\":\"OOM\"}";
  cJSON_AddBoolToObject(root, "ok", ok ? 1 : 0);
  cJSON_AddBoolToObject(root, "updated", updated ? 1 : 0);
  cJSON_AddBoolToObject(root, "applied", applied ? 1 : 0);
  cJSON_AddStringToObject(root, "status", status.c_str());
  cJSON_AddStringToObject(root, "current", current.c_str());
  cJSON_AddStringToObject(root, "latest", latest.c_str());
  cJSON_AddStringToObject(root, "message", message.c_str());
  char *printed = cJSON_PrintUnformatted(root);
  std::string out = printed ? printed : "{\"ok\":false}";
  if (printed)
    cJSON_free(printed);
  cJSON_Delete(root);
  return out;
}

bool apply_staged_elf(std::string &err_msg) {
  struct stat st {};
  if (::stat(kStagedElfPath, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size < 64 * 1024 || st.st_size > 64 * 1024 * 1024) {
    err_msg = "Staged MaxHEN.elf is missing or invalid";
    return false;
  }
  const int fd = ::open(kStagedElfPath, O_RDONLY);
  if (fd < 0) {
    err_msg = "Cannot open staged MaxHEN.elf";
    return false;
  }
  std::vector<uint8_t> elf(static_cast<size_t>(st.st_size));
  size_t done = 0;
  while (done < elf.size()) {
    const ssize_t r = ::read(fd, elf.data() + done, elf.size() - done);
    if (r <= 0) {
      if (r < 0 && errno == EINTR)
        continue;
      ::close(fd);
      err_msg = "Failed to read staged MaxHEN.elf";
      return false;
    }
    done += static_cast<size_t>(r);
  }
  ::close(fd);

  if (elf.size() < 4 || elf[0] != 0x7Fu || elf[1] != 'E' || elf[2] != 'L' ||
      elf[3] != 'F') {
    err_msg = "Staged update failed ELF header verification";
    return false;
  }
  if (!elfldr_remote_available()) {
    err_msg = "ELF loader on :9021 is not available";
    return false;
  }
  if (!elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, elf.data(),
                                   elf.size())) {
    err_msg = "Failed to send update ELF to :9021";
    return false;
  }
  return true;
}

void *boot_check_thread_main(void *) {
  // Wait for network interface, DNS, and util IPC server to settle after boot.
  ::sleep(25);
  const AutoUpdateConfig cfg = load_config();
  if (!cfg.enabled)
    return nullptr;

  LOG_INFO("[auto_updater] Running boot GitHub release check (auto_apply=%d)",
           cfg.auto_apply ? 1 : 0);
  std::string result_json;
  (void)run_auto_update(cfg.auto_apply, false, result_json);
  LOG_INFO("[auto_updater] Boot check result: %s", result_json.c_str());
  return nullptr;
}

} // namespace

AutoUpdateConfig load_config() {
  AutoUpdateConfig cfg{};
  if (FILE *fp = std::fopen(kConfigPath, "r")) {
    char buf[128];
    while (std::fgets(buf, sizeof(buf), fp)) {
      std::string line(buf);
      while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
        line.pop_back();
      if (line.rfind("enabled=", 0) == 0)
        cfg.enabled = (std::atoi(line.substr(8).c_str()) != 0);
      else if (line.rfind("auto_apply=", 0) == 0)
        cfg.auto_apply = (std::atoi(line.substr(11).c_str()) != 0);
    }
    std::fclose(fp);
  }
  return cfg;
}

bool save_config(const AutoUpdateConfig &cfg) {
  const std::string body =
      std::string("enabled=") + (cfg.enabled ? "1" : "0") +
      "\nauto_apply=" + (cfg.auto_apply ? "1" : "0") + "\n";
  return write_file_atomic(kConfigPath, body.data(), body.size());
}

bool run_auto_update(bool apply_now, bool force, std::string &out_json) {
  bool expected = false;
  if (!g_update_in_progress.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    out_json = build_json(false, false, false, "busy", MAXHEN_VERSION, "",
                          "An update is already in progress");
    return false;
  }

  struct Guard {
    ~Guard() { g_update_in_progress.store(false, std::memory_order_release); }
  } guard;

  std::string check_out;
  if (!IPC_Client::get_instance(true).check_update(check_out) ||
      check_out.empty()) {
    out_json = build_json(false, false, false, "check_failed", MAXHEN_VERSION,
                          "", "Failed to reach GitHub Releases API");
    return false;
  }

  cJSON *root = cJSON_Parse(check_out.c_str());
  if (!root) {
    out_json = build_json(false, false, false, "parse_failed", MAXHEN_VERSION,
                          "", "Invalid update check response");
    return false;
  }
  const cJSON *ok_it = cJSON_GetObjectItemCaseSensitive(root, "ok");
  const cJSON *cur_it = cJSON_GetObjectItemCaseSensitive(root, "current");
  const cJSON *lat_it = cJSON_GetObjectItemCaseSensitive(root, "latest");
  const cJSON *dl_it = cJSON_GetObjectItemCaseSensitive(root, "download_url");
  const std::string current =
      (cJSON_IsString(cur_it) && cur_it->valuestring) ? cur_it->valuestring
                                                      : MAXHEN_VERSION;
  const std::string latest =
      (cJSON_IsString(lat_it) && lat_it->valuestring) ? lat_it->valuestring
                                                      : "";
  const std::string dl_url =
      (cJSON_IsString(dl_it) && dl_it->valuestring) ? dl_it->valuestring : "";
  const bool check_ok = cJSON_IsTrue(ok_it);
  cJSON_Delete(root);

  if (!check_ok || latest.empty()) {
    out_json = build_json(false, false, false, "check_failed", current, latest,
                          "Could not determine latest GitHub release");
    return false;
  }

  if (!force && normalize_version(latest) == normalize_version(current)) {
    out_json = build_json(true, false, false, "up_to_date", current, latest,
                          "MaxHEN is already up to date (" + current + ")");
    return true;
  }

  if (dl_url.empty()) {
    out_json = build_json(false, false, false, "no_asset", current, latest,
                          "Latest release has no MaxHEN.elf asset yet");
    return false;
  }

  LOG_INFO("[auto_updater] Downloading MaxHEN %s -> %s from %s",
           current.c_str(), latest.c_str(), dl_url.c_str());
  std::string dl_out;
  if (!IPC_Client::get_instance(true).download_update(dl_url, dl_out) ||
      dl_out.empty()) {
    out_json = build_json(false, false, false, "download_failed", current,
                          latest, "Failed to download MaxHEN.elf from GitHub");
    return false;
  }
  cJSON *dl_root = cJSON_Parse(dl_out.c_str());
  const bool dl_ok =
      dl_root && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dl_root, "ok"));
  if (dl_root)
    cJSON_Delete(dl_root);
  if (!dl_ok) {
    out_json = build_json(false, false, false, "download_failed", current,
                          latest, "Downloaded MaxHEN.elf failed verification");
    return false;
  }

  if (!apply_now) {
    out_json = build_json(true, true, false, "staged", current, latest,
                          "Downloaded " + latest +
                              " and synced to Payload Manager");
    return true;
  }

  std::string apply_err;
  if (!apply_staged_elf(apply_err)) {
    out_json = build_json(false, true, false, "apply_failed", current, latest,
                          "Downloaded " + latest + " but apply failed: " +
                              apply_err);
    return false;
  }

  out_json = build_json(true, true, true, "applied", current, latest,
                        "Updated to " + latest + " and relaunching MaxHEN");
  return true;
}

void start_boot_check_if_enabled() {
  if (!load_config().enabled)
    return;
  pthread_t th{};
  if (pthread_create(&th, nullptr, boot_check_thread_main, nullptr) == 0)
    pthread_detach(th);
}

} // namespace max::daemon::auto_updater
