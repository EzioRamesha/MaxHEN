/* Copyright (C) 2026 MaxHEN
 *
 * Built-in PS5 system stability & compatibility tweaks:
 *  - Kstuff sysentvec pause/resume toggle (FW 3.00-14.23)
 *  - Offsetless 99.99 firmware version spoof
 *  - Hush: disable continuous background gameplay recording in SceAvCapture
 */
#pragma once

#include <string>

namespace max::daemon::tweaks {

struct TweaksStatus {
  bool kstuff_ps5_paused = false;
  bool kstuff_ps4_paused = false;
  bool kstuff_auto_pause = false;
  bool fw_spoofed = false;
  bool hush_active = false;
};

bool toggle_kstuff(int option, std::string &msg_out) noexcept;
bool set_kstuff_paused(bool paused, int option, std::string &msg_out) noexcept;
void set_kstuff_auto_pause(bool enabled) noexcept;
void on_game_started_kstuff(const std::string &title_id) noexcept;
void on_game_exited_kstuff() noexcept;
bool apply_fw_spoof_9999(std::string &msg_out) noexcept;
bool set_hush_recording(bool disable_recording, std::string &msg_out) noexcept;
TweaksStatus status() noexcept;

} // namespace max::daemon::tweaks
