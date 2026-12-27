/* Copyright (C) 2025-2026 MaxHEN / LightningMods
 *
 * Single-writer settings authority: atomic /data/MaxHEN/config.ini persistence
 * + /system_tmp/maxhen/settings_snapshot seqlock publication.
 */

#include "daemon_housekeeping.hpp"
#include "daemon_services.hpp"
#include "daemon_ops.hpp"
#include "force_120hz.hpp"
#include "usbc_dp_service.hpp"
#include "globalconf.hpp"
#include "ipc.hpp"
#include <max/app_jailbreak_policy.hpp>
#include <max/ipc_client.hpp>
#include <max/log_settings.hpp>
#include <max/notify_i18n.h>
#include <max/platform.h>
#include <max/ready.h>
#include <max/settings.hpp>

#include <mutex>

extern "C" int sceSystemServiceParamGetInt(int param_id, int *value);

namespace {

struct ConfigState {
  max::SettingsFileStamp last_stamp{};
  bool ever_loaded = false;
};

std::mutex config_mutex;
ConfigState config_state;

bool util_fields_changed(const max::Settings &a, const max::Settings &b) {
  return a.ui_lang != b.ui_lang || a.log_level != b.log_level ||
         a.log_max_bytes != b.log_max_bytes ||
         a.cheats_mirror != b.cheats_mirror;
}

void notify_util_reload_if_ready() {
  if (max_ready_is_set(MAX_READY_UTIL)) {
    IPC_Client::get_instance(true).reload_daemon_settings();
  }
}

void apply_daemon_settings_locked(const max::Settings &previous,
                                  const max::Settings &s, bool was_loaded,
                                  bool sync_fan_hardware) {
  const max_log_level effective = max::apply_log_settings(s);
  if (effective != static_cast<max_log_level>(s.log_level)) {
    LOG_WARN("[Daemon] log level '%s' unavailable in this build; using '%s'",
             max_log_level_name(static_cast<max_log_level>(s.log_level)),
             max_log_level_name(effective));
  }

  g_settings.store(s);
  if (!max::settings_shm_publish(s)) {
    LOG_WARN("[Daemon] failed to publish settings shared-memory snapshot");
  }

  if (!was_loaded ||
      max::app_jailbreak::decide_settings_sync(
          previous.app_jailbreak_enabled, previous.app_jailbreak_allowlist,
          s.app_jailbreak_enabled, s.app_jailbreak_allowlist) !=
          max::app_jailbreak::SettingsSyncAction::None) {
    app_jailbreak_set_enabled(s.app_jailbreak_enabled);
  }
  (void)max::daemon::force_120hz::sync_settings(s.unlock_hfr_vrr);
  max::daemon::usbc_dp::sync_settings(s.usbc_dp_enabled);

  if (sync_fan_hardware) {
    if (s.enable_fan_speed) {
      (void)set_fan_threshold(s.fan_threshold);
    } else if (was_loaded && previous.enable_fan_speed) {
      (void)restore_automatic_fan();
    }
  }
  fan_maintenance_notify_config_changed();
  direct_eth_notify_config_changed();
  fps_sampler_notify_state_changed();
  max::daemon::services::sync();

  int system_language = 1;
  if (s.ui_lang == max::kUiLanguageSystem)
    (void)sceSystemServiceParamGetInt(1, &system_language);
  max_notify_apply_ui_language(s.ui_lang, system_language);
}

} // namespace

max::SettingsStore g_settings;

bool load_settings(bool force) {
  bool notify_util = false;
  {
    std::lock_guard<std::mutex> lock(config_mutex);
    const bool was_loaded = config_state.ever_loaded;
    const max::Settings previous = g_settings.snapshot();
    const max::SettingsFileStamp stamp = max::settings_stat_stamp();

    if (!force && was_loaded && stamp == config_state.last_stamp) {
      return true;
    }

    if (!stamp.exists()) {
      LOG_ERROR("[Daemon] Config file not found. Creating default schema...");
      if (max::settings_ensure_default()) {
        max_notify(true, "notify.settings.created");
      }
    }

    LOG_INFO("[Daemon] Loading Settings from %s...", max::kConfigPathPrimary);
    max::Settings s{};
    const bool from_file = max::settings_load(&s);
    if (!from_file && stamp.exists()) {
      max_notify(true, "notify.settings.read_failed");
      return false;
    }

    if (from_file) {
      LOG_INFO("[Daemon] Reading Settings from %s",
               max::settings_last_loaded_path());
    } else {
      LOG_INFO("[Daemon] Using default settings (no config file)");
    }

    apply_daemon_settings_locked(previous, s, was_loaded,
                                 /*sync_fan_hardware=*/true);
    config_state.last_stamp = max::settings_stat_stamp();
    config_state.ever_loaded = true;
    notify_util = was_loaded && (force || util_fields_changed(previous, s));
  }

  if (notify_util) {
    notify_util_reload_if_ready();
  }
  return true;
}

bool update_settings_kv(const std::vector<max::SettingsKeyValue> &changes) {
  if (changes.empty())
    return true;

  bool notify_util = false;
  {
    std::lock_guard<std::mutex> lock(config_mutex);
    const bool was_loaded = config_state.ever_loaded;
    const max::Settings previous = g_settings.snapshot();
    max::Settings merged = previous;

    const max::SettingsFileStamp disk_stamp = max::settings_stat_stamp();
    if (disk_stamp.exists() && !(disk_stamp == config_state.last_stamp)) {
      max::Settings from_disk{};
      if (max::settings_load(&from_disk)) {
        merged = from_disk;
      }
    }

    if (!max::settings_apply_kv_pairs(&merged, changes)) {
      LOG_WARN("[Daemon] Rejected invalid settings update batch (%zu keys)",
               changes.size());
      return false;
    }

    if (merged.unlock_hfr_vrr &&
        merged.unlock_hfr_vrr != previous.unlock_hfr_vrr &&
        !max::daemon::force_120hz::sync_settings(true)) {
      LOG_WARN("[Daemon] SceShellCore HFR/VRR patch failed; rejecting "
               "unlock_hfr_vrr=true");
      return false;
    }

    if (!max::settings_save(merged)) {
      LOG_ERROR("[Daemon] Failed to persist %s", max::kConfigPathPrimary);
      return false;
    }

    config_state.last_stamp = max::settings_stat_stamp();
    config_state.ever_loaded = true;
    apply_daemon_settings_locked(previous, merged, was_loaded,
                                 /*sync_fan_hardware=*/true);
    notify_util = util_fields_changed(previous, merged);
  }

  if (notify_util) {
    notify_util_reload_if_ready();
  }
  return true;
}

bool commit_fan_settings(bool enabled, int speed) {
  std::lock_guard<std::mutex> lock(config_mutex);
  const bool was_loaded = config_state.ever_loaded;
  const max::Settings previous = g_settings.snapshot();
  max::Settings merged = previous;

  const max::SettingsFileStamp disk_stamp = max::settings_stat_stamp();
  if (disk_stamp.exists() && !(disk_stamp == config_state.last_stamp)) {
    max::Settings from_disk{};
    if (max::settings_load(&from_disk)) {
      merged = from_disk;
    }
  }

  merged.enable_fan_speed = enabled;
  if (enabled) {
    merged.fan_threshold = max::clamp_fan_threshold(speed);
  }

  const bool saved_ok = max::settings_save(merged);
  if (!saved_ok) {
    LOG_ERROR("[Daemon] Fan update: failed to persist %s",
              max::kConfigPathPrimary);
  } else {
    config_state.last_stamp = max::settings_stat_stamp();
    config_state.ever_loaded = true;
  }

  apply_daemon_settings_locked(previous, merged, was_loaded,
                               /*sync_fan_hardware=*/false);
  return saved_ok;
}
