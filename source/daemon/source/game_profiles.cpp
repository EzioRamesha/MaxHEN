/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Per-game runtime profiles (/data/MaxHEN/profiles/<TID>.cfg).
 */
#include "game_profiles.hpp"
#include "daemon_mem_scan.hpp"
#include "globalconf.hpp"

#include <max/log.h>
#include <max/notify.h>
#include <max/settings.hpp>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::game_profiles {
namespace {

constexpr const char *kProfilesDir = "/data/MaxHEN/profiles";

struct GameProfile {
  bool exists = false;
  bool enabled = false;
  bool overlay_enabled = false;
  bool overlay_fps = false;
  bool force_120hz = false;
  bool enable_fan_speed = false;
  bool fan_curve_enabled = false;
  bool unlock_hfr_vrr = false;
  int fan_threshold = 70;
};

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
  (void)::mkdir("/data/MaxHEN", 0777);
  FILE *fp = std::fopen("/data/MaxHEN/playtime.cfg", "w");
  if (!fp)
    return;
  for (const auto &[tid, e] : g_playtime) {
    std::fprintf(fp, "%s=%llu,%u,%lld\n", tid.c_str(),
                 static_cast<unsigned long long>(e.total_sec),
                 static_cast<unsigned>(e.sessions),
                 static_cast<long long>(e.last_played));
  }
  std::fclose(fp);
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
      p.fan_threshold = std::atoi(v.c_str());
  }
  std::fclose(fp);
  return p;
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

void mkdir_p_vault(const std::string &dir) {
  std::string cur;
  for (size_t i = 0; i < dir.size(); ++i) {
    cur.push_back(dir[i]);
    if (dir[i] == '/' && cur.size() > 1)
      (void)::mkdir(cur.c_str(), 0777);
  }
  if (!cur.empty())
    (void)::mkdir(cur.c_str(), 0777);
}

bool dir_has_files(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d) return false;
  bool any = false;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (de->d_name[0] == '.' &&
        (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
      continue;
    any = true;
    break;
  }
  ::closedir(d);
  return any;
}

bool copy_dir_vault(const std::string &src, const std::string &dst) {
  DIR *d = ::opendir(src.c_str());
  if (!d) return false;
  mkdir_p_vault(dst);
  bool ok = true;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (de->d_name[0] == '.' &&
        (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
      continue;
    const std::string sp = src + "/" + de->d_name;
    const std::string dp = dst + "/" + de->d_name;
    struct stat st {};
    if (::stat(sp.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      if (!copy_dir_vault(sp, dp)) ok = false;
    } else if (S_ISREG(st.st_mode)) {
      const int rfd = ::open(sp.c_str(), O_RDONLY);
      if (rfd < 0) { ok = false; continue; }
      const int wfd = ::open(dp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (wfd < 0) { ::close(rfd); ok = false; continue; }
      char buf[32768];
      ssize_t nr = 0;
      while ((nr = ::read(rfd, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < nr) {
          const ssize_t nw = ::write(wfd, buf + off, static_cast<size_t>(nr - off));
          if (nw <= 0) { ok = false; break; }
          off += nw;
        }
        if (!ok) break;
      }
      ::close(wfd);
      ::close(rfd);
    }
  }
  ::closedir(d);
  return ok;
}

uint64_t dir_size_bytes(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d) return 0;
  uint64_t tot = 0;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (de->d_name[0] == '.' &&
        (de->d_name[1] == '\0' || (de->d_name[1] == '.' && de->d_name[2] == '\0')))
      continue;
    const std::string p = dir + "/" + de->d_name;
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) tot += dir_size_bytes(p);
    else if (S_ISREG(st.st_mode)) tot += static_cast<uint64_t>(st.st_size);
  }
  ::closedir(d);
  return tot;
}

void sync_save_vault_tid_impl(const std::string &title_id, bool allow_restore) {
  if (!valid_tid(title_id))
    return;
  DIR *hd = ::opendir("/user/home");
  if (!hd) return;
  struct dirent *de = nullptr;
  while ((de = ::readdir(hd)) != nullptr) {
    if (de->d_name[0] == '.') continue;
    const std::string uid = de->d_name;
    const std::string live_sd = "/user/home/" + uid + "/savedata/" + title_id;
    const std::string live_md = "/user/home/" + uid + "/savedata_meta/" + title_id;
    const std::string vault_base = std::string(kSaveVaultDir) + "/" + uid + "/" + title_id;
    const std::string vault_sd = vault_base + "/savedata";
    const std::string vault_md = vault_base + "/savedata_meta";

    if (dir_has_files(live_sd)) {
      if (allow_restore) {
        // Skip slow backup copy on the synchronous game-launch path;
        // boot sync and background on_game_exited handle backups.
        continue;
      }
      if (copy_dir_vault(live_sd, vault_sd)) {
        if (dir_has_files(live_md))
          (void)copy_dir_vault(live_md, vault_md);
        struct stat usb_st {}, mnt_st {};
        if (::stat("/mnt/usb0", &usb_st) == 0 && S_ISDIR(usb_st.st_mode) &&
            ::stat("/mnt", &mnt_st) == 0 && usb_st.st_dev != mnt_st.st_dev) {
          mkdir_p_vault("/mnt/usb0/MaxHEN/save_vault");
          const std::string usb_base = "/mnt/usb0/MaxHEN/save_vault/" + uid + "/" + title_id;
          (void)copy_dir_vault(live_sd, usb_base + "/savedata");
          if (dir_has_files(live_md))
            (void)copy_dir_vault(live_md, usb_base + "/savedata_meta");
        }
        LOG_INFO("[save-vault] Synced %s (%s) -> vault", title_id.c_str(), uid.c_str());
      }
    } else if (allow_restore && dir_has_files(vault_sd)) {
      if (copy_dir_vault(vault_sd, live_sd)) {
        if (dir_has_files(vault_md))
          (void)copy_dir_vault(vault_md, live_md);
        LOG_INFO("[save-vault] Auto-restored %s (%s) from vault",
                 title_id.c_str(), uid.c_str());
        max_notify(1, "Save Vault: Auto-restored %s", title_id.c_str());
      }
    }
  }
  ::closedir(hd);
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

  if (g_saved.active && g_saved.title_id != title_id)
    restore_locked();

  const GameProfile p = read_profile_locked(title_id);
  if (!p.exists || !p.enabled)
    return;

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

  g_settings.update([&](max::Settings &s) {
    s.overlay_enabled = p.overlay_enabled;
    s.overlay_fps = p.overlay_fps;
    s.force_120hz = p.force_120hz;
    s.enable_fan_speed = p.enable_fan_speed;
    s.fan_curve_enabled = p.fan_curve_enabled;
    s.unlock_hfr_vrr = p.unlock_hfr_vrr;
    if (p.fan_threshold >= 50 && p.fan_threshold <= 85)
      s.fan_threshold = p.fan_threshold;
  });
  LOG_INFO("[profiles] Applied per-game profile for %s", title_id.c_str());
  max_notify(1, "Profile applied: %s", title_id.c_str());
}

void on_game_exited(const std::string &title_id) {
  std::string tid;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    tid = title_id.empty() ? g_active_tid : title_id;
    flush_active_playtime_locked();
    max::daemon::mem_scan::clear_freezes();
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
      sync_save_vault_tid_impl(*t, false);
      delete t;
      return nullptr;
    };
    if (pthread_create(&th, &attr, bg, arg) != 0)
      delete arg;
    pthread_attr_destroy(&attr);
  }
}

void sync_save_vault_for_tid(const std::string &title_id, bool allow_restore) {
  std::lock_guard<std::mutex> lk(g_mu);
  sync_save_vault_tid_impl(title_id, allow_restore);
}

int sync_all_save_vault() {
  std::lock_guard<std::mutex> lk(g_mu);
  int count = 0;
  DIR *hd = ::opendir("/user/home");
  if (!hd) return 0;
  struct dirent *ude = nullptr;
  while ((ude = ::readdir(hd)) != nullptr) {
    if (ude->d_name[0] == '.') continue;
    const std::string uid = ude->d_name;
    const std::string sd_root = "/user/home/" + uid + "/savedata";
    DIR *sd = ::opendir(sd_root.c_str());
    if (!sd) continue;
    struct dirent *tde = nullptr;
    while ((tde = ::readdir(sd)) != nullptr) {
      if (tde->d_name[0] == '.') continue;
      const std::string tid = tde->d_name;
      if (!valid_tid(tid)) continue;
      const std::string live_sd = sd_root + "/" + tid;
      if (!dir_has_files(live_sd)) continue;
      const std::string vault_base = std::string(kSaveVaultDir) + "/" + uid + "/" + tid;
      if (copy_dir_vault(live_sd, vault_base + "/savedata")) {
        const std::string live_md = "/user/home/" + uid + "/savedata_meta/" + tid;
        if (dir_has_files(live_md))
          (void)copy_dir_vault(live_md, vault_base + "/savedata_meta");
        ++count;
      }
    }
    ::closedir(sd);
  }
  ::closedir(hd);
  return count;
}

int mirror_vault_to_usb() {
  std::lock_guard<std::mutex> lk(g_mu);
  struct stat st {}, mnt_st {};
  if (::stat("/mnt/usb0", &st) != 0 || !S_ISDIR(st.st_mode) ||
      ::stat("/mnt", &mnt_st) != 0 || st.st_dev == mnt_st.st_dev)
    return -1;
  mkdir_p_vault("/mnt/usb0/MaxHEN/save_vault");
  int count = 0;
  DIR *vd = ::opendir(kSaveVaultDir);
  if (!vd) return 0;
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
      const std::string src_sd = upath + "/" + tid + "/savedata";
      if (!dir_has_files(src_sd)) continue;
      const std::string dst_base = "/mnt/usb0/MaxHEN/save_vault/" + uid + "/" + tid;
      if (copy_dir_vault(src_sd, dst_base + "/savedata")) {
        const std::string src_md = upath + "/" + tid + "/savedata_meta";
        if (dir_has_files(src_md))
          (void)copy_dir_vault(src_md, dst_base + "/savedata_meta");
        ++count;
      }
    }
    ::closedir(td);
  }
  ::closedir(vd);
  return count;
}

std::string get_save_vault_json() {
  std::lock_guard<std::mutex> lk(g_mu);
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
        const std::string vsd = upath + "/" + tid + "/savedata";
        if (!dir_has_files(vsd)) continue;
        const bool live = dir_has_files("/user/home/" + uid + "/savedata/" + tid);
        const uint64_t bytes = dir_size_bytes(vsd);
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

bool save_profile(const std::string &title_id, bool enabled,
                  bool overlay_enabled, bool overlay_fps, bool force_120hz,
                  bool enable_fan_speed, int fan_threshold) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!valid_tid(title_id))
    return false;
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir(kProfilesDir, 0777);
  FILE *fp = std::fopen(profile_path(title_id).c_str(), "w");
  if (!fp)
    return false;
  std::fprintf(fp,
               "enabled=%d\noverlay_enabled=%d\noverlay_fps=%d\n"
               "force_120hz=%d\nenable_fan_speed=%d\nfan_threshold=%d\n",
               enabled ? 1 : 0, overlay_enabled ? 1 : 0, overlay_fps ? 1 : 0,
               force_120hz ? 1 : 0, enable_fan_speed ? 1 : 0, fan_threshold);
  std::fclose(fp);
  return true;
}

} // namespace max::daemon::game_profiles
