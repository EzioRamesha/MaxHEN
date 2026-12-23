/* Copyright (C) 2026 MaxHEN
 *
 * Multi-signal, corroborated Crash Detection Engine.
 * Distinguishes real kernel/GPU/VFS deadlocks from normal gameplay pauses
 * (FMV cutscenes, loading screens, VRR transitions, heavy NVMe I/O, USB unplug).
 */
#pragma once

#include <cstdint>
#include <string>

namespace max::daemon::crash_engine {

enum class CrashTier : uint8_t {
  Healthy = 0,
  Warning = 1,          // Transient or isolated anomaly: log only
  SoftHang = 2,         // Subsystem stall / app crash: blackbox + local backup, NO poweroff
  CriticalDeadlock = 3  // Corroborated system/kernel/GPU/VFS hang: safe poweroff if armed
};

struct KlogFaultSnapshot {
  bool kernel_panic = false;      // kernel panic, Fatal trap, thermal shutdown, OOM
  bool gpu_hang = false;          // GPU hang, ring timeout, amdgpu GPU reset
  bool shellcore_frozen = false;  // [SceShellCore] Main thread has frozen
  bool unmount_deadlock = false;  // >= 12 unmount storm markers in 5s
  int unmount_hits = 0;
  bool app_crash = false;         // non-normal SIGSEGV or Fatal error
  bool usb_cam_error = false;     // CAM status: CCB request
};

struct CrashSignals {
  uint64_t now_ms = 0;
  bool auto_poweroff = true;
  bool is_sleeping = false;
  bool is_shutting_down = false;
  bool big_app_running = false;
  uint64_t shellui_hb_mono_ms = 0; // 0 if ShellUI PRX heartbeat not armed
  bool game_render_live = false;
  uint64_t vfs_inflight_ms = 0;
  bool ipc_alive = true;
  int cpu_pt_free_pct = -1; // -1 if unavailable
  int soc_temp_c = 0;       // 0 if unavailable
  KlogFaultSnapshot klog{};
};

struct CrashDecision {
  CrashTier tier = CrashTier::Healthy;
  int confidence = 0; // 0..100
  bool write_blackbox = false;
  bool trigger_local_backup = false;
  bool trigger_usb_backup = false;
  bool trigger_poweroff = false;
  uint32_t suppressed_false_positives = 0;
  std::string reason;
};

class CrashDetectionEngine {
public:
  static constexpr uint64_t kSubsystemStallMs = 20000;
  static constexpr uint64_t kVfsCorroboratedMs = 25000;
  static constexpr uint64_t kVfsHardDeadlockMs = 45000;
  static constexpr int kCriticalThermalC = 92;

  CrashDecision evaluate(const CrashSignals &in);
  void reset();

  uint64_t shellui_stall_ms(uint64_t now_ms) const;
  uint64_t game_stall_ms(uint64_t now_ms) const;
  uint32_t suppressed_false_positives() const { return suppressed_count_; }

private:
  bool seen_shellui_hb_ = false;
  bool seen_game_live_ = false;
  uint64_t last_shellui_hb_ms_ = 0;
  uint64_t shellui_stall_since_ms_ = 0;
  uint64_t game_stall_since_ms_ = 0;
  uint64_t shellcore_frozen_since_ms_ = 0;
  uint32_t gpu_hang_ticks_ = 0;
  uint32_t suppressed_count_ = 0;
  bool critical_fired_ = false;
  bool soft_fired_ = false;
};

} // namespace max::daemon::crash_engine
