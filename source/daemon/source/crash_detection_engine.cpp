/* Copyright (C) 2026 MaxHEN
 *
 * Multi-signal, corroborated Crash Detection Engine implementation.
 */
#include "crash_detection_engine.hpp"

namespace max::daemon::crash_engine {

CrashDecision CrashDetectionEngine::evaluate(const CrashSignals &in) {
  CrashDecision out{};
  out.suppressed_false_positives = suppressed_count_;

  if (critical_fired_)
    return out;

  // Rule 1: Never trigger crash/poweroff during Rest Mode or active shutdown.
  if (in.is_sleeping || in.is_shutting_down) {
    shellui_stall_since_ms_ = 0;
    game_stall_since_ms_ = 0;
    shellcore_frozen_since_ms_ = 0;
    gpu_hang_ticks_ = 0;
    seen_game_live_ = false;
    soft_fired_ = false;
    return out;
  }

  // Track ShellUI OnRender heartbeat stall (paused naturally while a game is running).
  if (in.big_app_running) {
    shellui_stall_since_ms_ = 0;
  } else if (in.shellui_hb_mono_ms > 0) {
    if (!seen_shellui_hb_ || in.shellui_hb_mono_ms != last_shellui_hb_ms_) {
      seen_shellui_hb_ = true;
      last_shellui_hb_ms_ = in.shellui_hb_mono_ms;
      shellui_stall_since_ms_ = 0;
    } else if (shellui_stall_since_ms_ == 0) {
      shellui_stall_since_ms_ = in.now_ms;
    }
  }

  // Track in-game render pause (note: alone this is NOT a crash).
  if (!in.big_app_running) {
    seen_game_live_ = false;
    game_stall_since_ms_ = 0;
  } else if (in.game_render_live) {
    seen_game_live_ = true;
    game_stall_since_ms_ = 0;
  } else if (seen_game_live_) {
    if (game_stall_since_ms_ == 0)
      game_stall_since_ms_ = in.now_ms;
  }

  if (in.klog.shellcore_frozen) {
    if (shellcore_frozen_since_ms_ == 0)
      shellcore_frozen_since_ms_ = in.now_ms;
  } else {
    shellcore_frozen_since_ms_ = 0;
  }

  if (in.klog.gpu_hang) {
    ++gpu_hang_ticks_;
  } else {
    gpu_hang_ticks_ = 0;
  }

  const uint64_t ui_stall = shellui_stall_ms(in.now_ms);
  const uint64_t gm_stall = game_stall_ms(in.now_ms);
  const uint64_t sc_stall =
      (shellcore_frozen_since_ms_ != 0 && in.now_ms > shellcore_frozen_since_ms_)
          ? (in.now_ms - shellcore_frozen_since_ms_)
          : 0;
  const bool pt_exhausted = (in.cpu_pt_free_pct >= 0 && in.cpu_pt_free_pct < 3);

  // Tier 3A: Direct fatal kernel / thermal events.
  if (in.klog.kernel_panic) {
    critical_fired_ = true;
    out.tier = CrashTier::CriticalDeadlock;
    out.confidence = 100;
    out.write_blackbox = true;
    out.trigger_local_backup = false;
    out.trigger_poweroff = in.auto_poweroff;
    out.reason = "Kernel panic / fatal trap / OOM";
    return out;
  }

  if (in.soc_temp_c >= kCriticalThermalC) {
    critical_fired_ = true;
    out.tier = CrashTier::CriticalDeadlock;
    out.confidence = 98;
    out.write_blackbox = true;
    out.trigger_local_backup = true;
    out.trigger_poweroff = in.auto_poweroff;
    out.reason = "Critical thermal threshold exceeded";
    return out;
  }

  // Tier 3B: Corroborated GPU hardware hang (requires render/UI stall + VFS stall).
  const bool gpu_stall_corroborated =
      in.big_app_running ? (gm_stall >= kSubsystemStallMs)
                         : (ui_stall >= kSubsystemStallMs);
  if (in.klog.gpu_hang && !in.game_render_live && gpu_hang_ticks_ >= 3 &&
      in.vfs_inflight_ms >= 5000 && gpu_stall_corroborated) {
    critical_fired_ = true;
    out.tier = CrashTier::CriticalDeadlock;
    out.confidence = 95;
    out.write_blackbox = true;
    out.trigger_local_backup = true;
    out.trigger_usb_backup = !in.klog.usb_cam_error;
    out.trigger_poweroff = in.auto_poweroff;
    out.reason = "Corroborated GPU hardware ring hang";
    return out;
  }

  // Tier 3C: Corroborated VFS / storage deadlock (never fire on raw VFS stall
  // alone, on cutscene/idle + 25s I/O alone, or while a game is actively rendering).
  const bool vfs_hard_corroborated =
      in.klog.unmount_deadlock || sc_stall >= 10000 ||
      (in.vfs_inflight_ms >= kVfsHardDeadlockMs &&
       (ui_stall >= kSubsystemStallMs || gm_stall >= kSubsystemStallMs));
  if (in.vfs_inflight_ms >= kVfsCorroboratedMs && vfs_hard_corroborated &&
      !(in.big_app_running && in.game_render_live)) {
    critical_fired_ = true;
    out.tier = CrashTier::CriticalDeadlock;
    out.confidence = 96;
    out.write_blackbox = true;
    out.trigger_local_backup = false; // VFS is deadlocked; avoid hanging on save writes
    out.trigger_poweroff = in.auto_poweroff;
    out.reason = "Corroborated VFS/storage deadlock";
    return out;
  }

  // Tier 3D: Multi-signal quorum (>=2 independent non-ShellUI-duplicate failures).
  // Never double-count ShellUI stall + !ipc_alive as a system deadlock (e.g.
  // during screen dim, idle media/VLC playback, or ShellUI reload).
  int quorum = 0;
  if (ui_stall >= kSubsystemStallMs && in.vfs_inflight_ms >= 15000)
    ++quorum;
  if (gm_stall >= kSubsystemStallMs && in.vfs_inflight_ms >= 15000)
    ++quorum;
  if (sc_stall >= 10000)
    ++quorum;
  if (pt_exhausted)
    ++quorum;
  if (in.klog.unmount_deadlock && in.klog.unmount_hits >= 30 &&
      in.vfs_inflight_ms >= 15000)
    ++quorum;

  if (quorum >= 2 && !(in.big_app_running && in.game_render_live)) {
    critical_fired_ = true;
    out.tier = CrashTier::CriticalDeadlock;
    out.confidence = 90;
    out.write_blackbox = true;
    out.trigger_local_backup = (in.vfs_inflight_ms < 15000);
    out.trigger_usb_backup = out.trigger_local_backup && !in.klog.usb_cam_error;
    out.trigger_poweroff = in.auto_poweroff;
    out.reason = "Multi-signal system deadlock (quorum >= 2)";
    return out;
  }

  // Tier 2: Recoverable subsystem stall / app crash / unmount storm -> NO poweroff.
  if (in.klog.unmount_deadlock || in.klog.app_crash || sc_stall >= 5000) {
    out.tier = CrashTier::SoftHang;
    out.confidence = 75;
    if (!soft_fired_) {
      soft_fired_ = true;
      out.write_blackbox = true;
      out.trigger_local_backup = (in.vfs_inflight_ms < 15000);
      out.trigger_usb_backup = out.trigger_local_backup && !in.klog.usb_cam_error;
    }
    out.trigger_poweroff = false;
    out.reason = in.klog.unmount_deadlock
                     ? "PFS unmount storm (non-fatal)"
                     : (in.klog.app_crash ? "App-level crash (non-fatal)"
                                          : "SceShellCore stall (recovering)");
    return out;
  }

  // Tier 1: Isolated render/UI pause or USB glitch -> suppress false poweroff.
  if (gm_stall >= kSubsystemStallMs || ui_stall >= kSubsystemStallMs ||
      in.klog.usb_cam_error) {
    if (gm_stall >= kSubsystemStallMs || ui_stall >= kSubsystemStallMs)
      ++suppressed_count_;
    out.suppressed_false_positives = suppressed_count_;
    out.tier = CrashTier::Warning;
    out.confidence = 30;
    out.trigger_poweroff = false;
    out.reason = in.klog.usb_cam_error
                     ? "USB CAM I/O warning (ignored for poweroff)"
                     : "Isolated render/UI pause (cutscene/loading/idle)";
    return out;
  }

  return out;
}

uint64_t CrashDetectionEngine::shellui_stall_ms(uint64_t now_ms) const {
  if (!seen_shellui_hb_ || shellui_stall_since_ms_ == 0 ||
      now_ms <= shellui_stall_since_ms_)
    return 0;
  return now_ms - shellui_stall_since_ms_;
}

uint64_t CrashDetectionEngine::game_stall_ms(uint64_t now_ms) const {
  if (!seen_game_live_ || game_stall_since_ms_ == 0 ||
      now_ms <= game_stall_since_ms_)
    return 0;
  return now_ms - game_stall_since_ms_;
}

void CrashDetectionEngine::reset() {
  seen_shellui_hb_ = false;
  seen_game_live_ = false;
  last_shellui_hb_ms_ = 0;
  shellui_stall_since_ms_ = 0;
  game_stall_since_ms_ = 0;
  shellcore_frozen_since_ms_ = 0;
  gpu_hang_ticks_ = 0;
  suppressed_count_ = 0;
  critical_fired_ = false;
  soft_fired_ = false;
}

} // namespace max::daemon::crash_engine
