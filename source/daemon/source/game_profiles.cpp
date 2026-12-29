/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Per-game runtime profiles (/data/MaxHEN/profiles/<TID>.cfg).
 */
#include "game_profiles.hpp"
#include "daemon_mem_scan.hpp"
#include "daemon_system_tweaks.hpp"
#include "globalconf.hpp"
#include "save_data_store.hpp"

#include <max/fs.h>
#include <max/log.h>
#include <max/notify.h>
#include <max/settings.hpp>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unistd.h>

namespace max::daemon::game_profiles {
namespace {

constexpr const char *kProfilesDir = "/data/MaxHEN/profiles";
constexpr int kMinFanTargetC = 45;
constexpr int kMaxFanTargetC = 85;

int clamp_profile_fan_target(int t) {
  if (t < kMinFanTargetC)
    return kMinFanTargetC;
  if (t > kMaxFanTargetC)
    return kMaxFanTargetC;
  return t;
}

struct SavedGlobalState {
  bool active = false;
  std::string title_id;
  bool overlay_enabled = false;
  bool overlay_fps = false;
  bool force_120hz = false;
  bool enable_fan_speed = false;
  bool fan_curve_enabled = false;
  bool unlock_hfr_vrr = false;
  int fan_threshold = 70;
};

std::mutex g_mu;
std::mutex g_vault_mu;
SavedGlobalState g_saved;

struct PlaytimeEntry {
  uint64_t total_sec = 0;
  uint32_t sessions = 0;
  int64_t last_played = 0;
};
std::map<std::string, PlaytimeEntry> g_playtime;
bool g_playtime_loaded = false;
std::string g_active_tid;
std::time_t g_active_start = 0;

void load_playtime_locked() {
  if (g_playtime_loaded)
    return;
  g_playtime_loaded = true;
  FILE *fp = std::fopen("/data/MaxHEN/playtime.cfg", "r");
  if (!fp)
    return;
  char buf[256];
  while (std::fgets(buf, sizeof(buf), fp)) {
    char tid[32]{};
    unsigned long long sec = 0;
    unsigned int sess = 0;
    long long last = 0;
    if (std::sscanf(buf, "%31[^=]=%llu,%u,%lld", tid, &sec, &sess, &last) >= 2) {
      g_playtime[tid] = {static_cast<uint64_t>(sec), static_cast<uint32_t>(sess),
                         static_cast<int64_t>(last)};
    }
  }
  std::fclose(fp);
}

void save_playtime_locked() {
  std::string out;
  char line[128];
  for (const auto &[tid, e] : g_playtime) {
    const int n = std::snprintf(line, sizeof(line), "%s=%llu,%u,%lld\n",
                                tid.c_str(),
                                static_cast<unsigned long long>(e.total_sec),
                                static_cast<unsigned>(e.sessions),
                                static_cast<long long>(e.last_played));
    if (n > 0)
      out.append(line, static_cast<size_t>(n));
  }
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)write_file_atomic("/data/MaxHEN/playtime.cfg", out.data(), out.size());
}

void flush_active_playtime_locked() {
  if (g_active_tid.empty() || g_active_start <= 0)
    return;
  const std::time_t now = std::time(nullptr);
  if (now > g_active_start) {
    load_playtime_locked();
    auto &e = g_playtime[g_active_tid];
    e.total_sec += static_cast<uint64_t>(now - g_active_start);
    e.last_played = static_cast<int64_t>(now);
    save_playtime_locked();
  }
  g_active_tid.clear();
  g_active_start = 0;
}

bool valid_tid(const std::string &tid) {
  if (tid.size() < 4 || tid.size() > 16)
    return false;
  for (unsigned char c : tid) {
    if (!std::isalnum(c) && c != '_' && c != '-')
      return false;
  }
  return true;
}

std::string profile_path(const std::string &tid) {
  return std::string(kProfilesDir) + "/" + tid + ".cfg";
}

GameProfile read_profile_locked(const std::string &tid) {
  GameProfile p;
  if (!valid_tid(tid))
    return p;
  FILE *fp = std::fopen(profile_path(tid).c_str(), "r");
  if (!fp)
    return p;
  p.exists = true;
  char buf[128];
  while (std::fgets(buf, sizeof(buf), fp)) {
    std::string line(buf);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
      line.pop_back();
    const size_t eq = line.find('=');
    if (eq == std::string::npos)
      continue;
    const std::string k = line.substr(0, eq);
    const std::string v = line.substr(eq + 1);
    if (k == "enabled")
      p.enabled = (v == "1");
    else if (k == "overlay_enabled")
      p.overlay_enabled = (v == "1");
    else if (k == "overlay_fps")
      p.overlay_fps = (v == "1");
    else if (k == "force_120hz")
      p.force_120hz = (v == "1");
    else if (k == "enable_fan_speed")
      p.enable_fan_speed = (v == "1");
    else if (k == "fan_curve_enabled")
      p.fan_curve_enabled = (v == "1");
    else if (k == "unlock_hfr_vrr")
      p.unlock_hfr_vrr = (v == "1");
    else if (k == "fan_threshold")
      p.fan_threshold = clamp_profile_fan_target(std::atoi(v.c_str()));
  }
  std::fclose(fp);
  return p;
}

void apply_profile_to_settings_locked(const std::string &title_id,
                                      const GameProfile &p) {
  if (!g_saved.active) {
    const max::Settings cur = g_settings.snapshot();
    g_saved.active = true;
    g_saved.title_id = title_id;
    g_saved.overlay_enabled = cur.overlay_enabled;
    g_saved.overlay_fps = cur.overlay_fps;
    g_saved.force_120hz = cur.force_120hz;
    g_saved.enable_fan_speed = cur.enable_fan_speed;
    g_saved.fan_curve_enabled = cur.fan_curve_enabled;
    g_saved.unlock_hfr_vrr = cur.unlock_hfr_vrr;
    g_saved.fan_threshold = cur.fan_threshold;
  }

  const int target = clamp_profile_fan_target(p.fan_threshold);
  g_settings.update([&](max::Settings &s) {
    s.overlay_enabled = p.overlay_enabled;
    s.overlay_fps = p.overlay_fps;
    s.force_120hz = p.force_120hz;
    s.enable_fan_speed = p.enable_fan_speed;
    s.fan_curve_enabled = p.fan_curve_enabled;
    s.unlock_hfr_vrr = p.unlock_hfr_vrr;
    s.fan_threshold = target;
  });
}

void restore_locked() {
  if (!g_saved.active)
    return;
  const SavedGlobalState snap = g_saved;
  g_saved = SavedGlobalState{};
  g_settings.update([&](max::Settings &s) {
    s.overlay_enabled = snap.overlay_enabled;
    s.overlay_fps = snap.overlay_fps;
    s.force_120hz = snap.force_120hz;
    s.enable_fan_speed = snap.enable_fan_speed;
    s.fan_curve_enabled = snap.fan_curve_enabled;
    s.unlock_hfr_vrr = snap.unlock_hfr_vrr;
    s.fan_threshold = snap.fan_threshold;
  });
  LOG_INFO("[profiles] Restored global settings after %s",
           snap.title_id.c_str());
}

constexpr const char *kSaveVaultDir = "/data/MaxHEN/save_vault";


void sync_save_vault_tid_impl(const std::string &title_id, bool allow_restore) {
  std::string usb_vault;
  struct stat usb_st {}, mnt_st {};
  if (::stat("/mnt/usb0", &usb_st) == 0 && S_ISDIR(usb_st.st_mode) &&
      ::stat("/mnt", &mnt_st) == 0 && usb_st.st_dev != mnt_st.st_dev) {
    usb_vault = "/mnt/usb0/MaxHEN/save_vault";
  }
  const VaultSyncResult r = default_save_store().sync_title_to_vault(
      title_id, allow_restore, usb_vault);
  if (r.synced_profiles > 0) {
    LOG_INFO("[save-vault] Synced %s (%d profile(s)) -> vault",
             title_id.c_str(), r.synced_profiles);
  }
  if (r.restored_profiles > 0) {
    LOG_INFO("[save-vault] Auto-restored %s (%d profile(s)) from vault",
             title_id.c_str(), r.restored_profiles);
    max_notify(1, "Save Vault: Auto-restored %s", title_id.c_str());
  }
}

} // namespace

void on_game_started(const std::string &title_id) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!valid_tid(title_id))
    return;
  flush_active_playtime_locked();
  load_playtime_locked();
  {
    auto &e = g_playtime[title_id];
    ++e.sessions;
    e.last_played = static_cast<int64_t>(std::time(nullptr));
    save_playtime_locked();
  }
  g_active_tid = title_id;
  g_active_start = std::time(nullptr);
  sync_save_vault_tid_impl(title_id, true);
  max::daemon::tweaks::on_game_started_kstuff(title_id);

  if (g_saved.active && g_saved.title_id != title_id)
    restore_locked();

  const GameProfile p = read_profile_locked(title_id);
  if (!p.exists || !p.enabled)
    return;

  apply_profile_to_settings_locked(title_id, p);
  LOG_INFO("[profiles] Applied per-game profile for %s (fan=%s %dC)",
           title_id.c_str(), p.enable_fan_speed ? "on" : "off",
           p.fan_threshold);
  max_notify(1, "Profile applied: %s", title_id.c_str());
}

void on_game_exited(const std::string &title_id) {
  std::string tid;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    tid = title_id.empty() ? g_active_tid : title_id;
    flush_active_playtime_locked();
    max::daemon::mem_scan::clear_freezes();
    max::daemon::tweaks::on_game_exited_kstuff();
    if (g_saved.active &&
        (title_id.empty() || g_saved.title_id == title_id)) {
      restore_locked();
    }
  }
  if (valid_tid(tid)) {
    std::string *arg = new std::string(tid);
    pthread_t th{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    auto bg = [](void *vp) -> void * {
      std::string *t = static_cast<std::string *>(vp);
      {
        std::lock_guard<std::mutex> lk(g_vault_mu);
        sync_save_vault_tid_impl(*t, false);
      }
      delete t;
      return nullptr;
    };
    if (pthread_create(&th, &attr, bg, arg) != 0)
      delete arg;
    pthread_attr_destroy(&attr);
  }
}

void sync_save_vault_for_tid(const std::string &title_id, bool allow_restore) {
  std::lock_guard<std::mutex> lk(g_vault_mu);
  sync_save_vault_tid_impl(title_id, allow_restore);
}

int sync_all_save_vault() {
  std::lock_guard<std::mutex> lk(g_vault_mu);
  return default_save_store().sync_all_to_vault();
}

int mirror_vault_to_usb() {
  std::lock_guard<std::mutex> lk(g_vault_mu);
  struct stat st {}, mnt_st {};
  if (::stat("/mnt/usb0", &st) != 0 || !S_ISDIR(st.st_mode) ||
      ::stat("/mnt", &mnt_st) != 0 || st.st_dev == mnt_st.st_dev)
    return -1;
  return default_save_store().mirror_vault_to_usb("/mnt/usb0/MaxHEN/save_vault");
}

void rm_tree_local(const std::string &path) {
  DIR *d = ::opendir(path.c_str());
  if (d) {
    struct dirent *e = nullptr;
    while ((e = ::readdir(d)) != nullptr) {
      if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0)
        continue;
      const std::string child = path + "/" + e->d_name;
      struct stat st {};
      if (::lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
        rm_tree_local(child);
      else
        (void)::unlink(child.c_str());
    }
    ::closedir(d);
    (void)::rmdir(path.c_str());
  } else {
    (void)::unlink(path.c_str());
  }
}

std::string get_save_vault_json() {
  std::lock_guard<std::mutex> lk(g_vault_mu);
  std::string j = "{\"ok\":true,\"entries\":[";
  bool first = true;
  DIR *vd = ::opendir(kSaveVaultDir);
  if (vd) {
    struct dirent *ude = nullptr;
    while ((ude = ::readdir(vd)) != nullptr) {
      if (ude->d_name[0] == '.') continue;
      const std::string uid = ude->d_name;
      const std::string upath = std::string(kSaveVaultDir) + "/" + uid;
      DIR *td = ::opendir(upath.c_str());
      if (!td) continue;
      struct dirent *tde = nullptr;
      while ((tde = ::readdir(td)) != nullptr) {
        if (tde->d_name[0] == '.') continue;
        const std::string tid = tde->d_name;
        // Reclaim stale .stage.<pid>.<seq> / .old.<pid>.<seq> / .bak.<pid>.<seq>
        // directories left behind by interrupted/crashed syncs from dead PIDs.
        if (!SaveDataStore::is_valid_title_id(tid)) {
          const size_t pos = tid.find(".stage.");
          const size_t pos2 = tid.find(".old.");
          const size_t pos3 = tid.find(".bak.");
          const size_t marker = (pos != std::string::npos) ? pos + 7
                              : (pos2 != std::string::npos) ? pos2 + 5
                              : (pos3 != std::string::npos) ? pos3 + 5
                                                            : std::string::npos;
          if (marker != std::string::npos) {
            const long long owner_pid = std::strtoll(tid.c_str() + marker, nullptr, 10);
            if (owner_pid > 0 && owner_pid != static_cast<long long>(::getpid())) {
              rm_tree_local(upath + "/" + tid);
            }
          }
          continue;
        }
        const std::string vsd_ps5 = upath + "/" + tid + "/savedata_prospero";
        const std::string vsd_ps4 = upath + "/" + tid + "/savedata";
        const std::string &vsd =
            SaveDataStore::dir_has_files(vsd_ps5) ? vsd_ps5 : vsd_ps4;
        if (!SaveDataStore::dir_has_files(vsd)) continue;
        const bool live =
            !default_save_store().resolve_primary_save_dir(uid, tid).empty();
        const uint64_t bytes = SaveDataStore::dir_size_bytes(vsd);
        if (!first) j += ",";
        first = false;
        j += "{\"uid\":\"" + uid + "\",\"tid\":\"" + tid +
             "\",\"bytes\":" + std::to_string(bytes) +
             ",\"live\":" + (live ? "true" : "false") + "}";
      }
      ::closedir(td);
    }
    ::closedir(vd);
  }
  j += "]}";
  return j;
}

std::string get_playtime_json() {
  std::lock_guard<std::mutex> lk(g_mu);
  load_playtime_locked();
  std::string j = "{\"ok\":true,\"games\":{";
  bool first = true;
  const std::time_t now = std::time(nullptr);
  for (const auto &[tid, e] : g_playtime) {
    uint64_t sec = e.total_sec;
    if (tid == g_active_tid && g_active_start > 0 && now > g_active_start)
      sec += static_cast<uint64_t>(now - g_active_start);
    if (!first)
      j += ",";
    first = false;
    j += "\"" + tid + "\":{\"seconds\":" + std::to_string(sec) +
         ",\"sessions\":" + std::to_string(e.sessions) +
         ",\"last_played\":" + std::to_string(e.last_played) + "}";
  }
  j += "}}";
  return j;
}

std::string get_profile_json(const std::string &title_id) {
  std::lock_guard<std::mutex> lk(g_mu);
  const GameProfile p = read_profile_locked(title_id);
  char buf[320];
  std::snprintf(
      buf, sizeof(buf),
      "{\"ok\":true,\"tid\":\"%s\",\"exists\":%s,\"enabled\":%s,"
      "\"overlay_enabled\":%s,\"overlay_fps\":%s,\"force_120hz\":%s,"
      "\"enable_fan_speed\":%s,\"fan_threshold\":%d}",
      valid_tid(title_id) ? title_id.c_str() : "",
      p.exists ? "true" : "false", p.enabled ? "true" : "false",
      p.overlay_enabled ? "true" : "false", p.overlay_fps ? "true" : "false",
      p.force_120hz ? "true" : "false", p.enable_fan_speed ? "true" : "false",
      p.fan_threshold);
  return buf;
}

std::string get_all_profiles_json() {
  std::lock_guard<std::mutex> lk(g_mu);
  std::string j = "{\"ok\":true,\"profiles\":{";
  bool first = true;
  DIR *d = ::opendir(kProfilesDir);
  if (d) {
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      const std::string name(de->d_name);
      if (name.size() <= 4 || name.substr(name.size() - 4) != ".cfg")
        continue;
      const std::string tid = name.substr(0, name.size() - 4);
      if (!valid_tid(tid))
        continue;
      const GameProfile p = read_profile_locked(tid);
      if (!p.exists)
        continue;
      char buf[256];
      std::snprintf(
          buf, sizeof(buf),
          "%s\"%s\":{\"enabled\":%s,\"overlay_enabled\":%s,"
          "\"overlay_fps\":%s,\"force_120hz\":%s,"
          "\"enable_fan_speed\":%s,\"fan_threshold\":%d}",
          first ? "" : ",", tid.c_str(), p.enabled ? "true" : "false",
          p.overlay_enabled ? "true" : "false",
          p.overlay_fps ? "true" : "false",
          p.force_120hz ? "true" : "false",
          p.enable_fan_speed ? "true" : "false", p.fan_threshold);
      j += buf;
      first = false;
    }
    ::closedir(d);
  }
  j += "}}";
  return j;
}

bool save_profile(const std::string &title_id, const GameProfile &profile) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!valid_tid(title_id))
    return false;
  const int clamped_temp = clamp_profile_fan_target(profile.fan_threshold);
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir(kProfilesDir, 0777);
  char buf[256];
  const int n = std::snprintf(
      buf, sizeof(buf),
      "enabled=%d\noverlay_enabled=%d\noverlay_fps=%d\n"
      "force_120hz=%d\nenable_fan_speed=%d\nfan_threshold=%d\n",
      profile.enabled ? 1 : 0, profile.overlay_enabled ? 1 : 0,
      profile.overlay_fps ? 1 : 0, profile.force_120hz ? 1 : 0,
      profile.enable_fan_speed ? 1 : 0, clamped_temp);
  if (n <= 0)
    return false;
  if (!write_file_atomic(profile_path(title_id).c_str(), buf,
                         static_cast<size_t>(n)))
    return false;
  if (g_active_tid == title_id) {
    if (profile.enabled) {
      apply_profile_to_settings_locked(title_id, read_profile_locked(title_id));
    } else if (g_saved.active && g_saved.title_id == title_id) {
      restore_locked();
    }
  }
  return true;
}

bool delete_profile(const std::string &title_id) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!valid_tid(title_id))
    return false;
  (void)::unlink(profile_path(title_id).c_str());
  if (g_saved.active && g_saved.title_id == title_id)
    restore_locked();
  return true;
}

} // namespace max::daemon::game_profiles
