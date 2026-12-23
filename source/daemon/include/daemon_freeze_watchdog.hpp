/* Copyright (C) 2026 MaxHEN
 *
 * Multi-signal freeze watchdog (<= 20s in-game/ShellUI stall + VFS probe)
 * and dirty-shutdown session marker.
 */
#pragma once

#include <cstdint>
#include <string>

namespace max::daemon::freeze_watchdog {

struct FreezeEvalInput {
  uint64_t now_ms = 0;
  bool auto_poweroff = true;
  bool is_sleeping = false;
  bool big_app_running = false;
  uint64_t shellui_hb_mono_ms = 0; // 0 if never observed
  bool game_render_live = false;
  uint64_t vfs_inflight_ms = 0; // >0 while a VFS fsync probe is blocked
};

struct FreezeEvalResult {
  bool triggered = false;
  std::string reason;
};

class FreezePolicy {
public:
  static constexpr uint64_t kStallThresholdMs = 18000; // <= 20s total with flush
  static constexpr uint64_t kVfsHangThresholdMs = 8000;

  FreezeEvalResult evaluate(const FreezeEvalInput &in);
  uint64_t current_shellui_stall_ms(uint64_t now_ms) const;
  void reset();

private:
  bool seen_shellui_hb_ = false;
  bool seen_game_live_ = false;
  uint64_t last_shellui_hb_ms_ = 0;
  uint64_t shellui_stall_since_ms_ = 0;
  uint64_t game_stall_since_ms_ = 0;
  bool fired_ = false;
};

struct WatchdogStatus {
  bool armed = false;
  bool unclean_shutdown = false;
  uint64_t shellui_stall_ms = 0;
  uint64_t vfs_inflight_ms = 0;
};

using TriggerCb = void (*)(const char *reason, bool severe_freeze);

void init_session_marker() noexcept;
void clear_session_marker() noexcept;
bool unclean_shutdown_detected() noexcept;

bool start(TriggerCb cb) noexcept;
void stop() noexcept;
void reset_shellui_heartbeat() noexcept;
void mark_shutting_down() noexcept;
WatchdogStatus status() noexcept;

} // namespace max::daemon::freeze_watchdog
