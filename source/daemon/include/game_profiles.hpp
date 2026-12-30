/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Per-game runtime profiles (/data/MaxHEN/profiles/<TID>.cfg).
 * Automatically applies per-title overrides on game start and restores the
 * user's global Settings when the game exits.
 */
#pragma once

#include <string>

namespace max::daemon::game_profiles {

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
  std::string payload_path;
  bool payload_kill_on_exit = true;
};

void on_pre_game_launch(const std::string &title_id);
void on_game_started(const std::string &title_id);
void on_game_exited(const std::string &title_id);

void sync_save_vault_for_tid(const std::string &title_id, bool allow_restore);
int sync_all_save_vault();
int mirror_vault_to_usb();
std::string get_save_vault_json();

std::string get_playtime_json();
std::string get_profile_json(const std::string &title_id);
std::string get_all_profiles_json();
bool save_profile(const std::string &title_id, const GameProfile &profile);
bool delete_profile(const std::string &title_id);

} // namespace max::daemon::game_profiles
