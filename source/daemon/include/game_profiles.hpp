/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Per-game runtime profiles (/data/MaxHEN/profiles/<TID>.cfg).
 * Automatically applies per-title overrides on game start and restores the
 * user's global Settings when the game exits.
 */
#pragma once

#include <string>

namespace max::daemon::game_profiles {

void on_game_started(const std::string &title_id);
void on_game_exited(const std::string &title_id);

void sync_save_vault_for_tid(const std::string &title_id, bool allow_restore);
int sync_all_save_vault();
int mirror_vault_to_usb();
std::string get_save_vault_json();

std::string get_playtime_json();
std::string get_profile_json(const std::string &title_id);
std::string get_all_profiles_json();
bool save_profile(const std::string &title_id, bool enabled,
                  bool overlay_enabled, bool overlay_fps, bool force_120hz,
                  bool enable_fan_speed, int fan_threshold);
bool delete_profile(const std::string &title_id);

} // namespace max::daemon::game_profiles
