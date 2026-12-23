/* Copyright (C) 2026 MaxHEN
 *
 * Pure, clock-injected KlogRingAnalyzer module.
 * Owns the kernel log ring buffer, tail() pagination, SIGSEGV "normal"
 * filtering, PFS unmount sliding-window deadlock detection, and
 * snapshot/emergency-backup cooldowns.
 */
#pragma once

#include "crash_detection_engine.hpp"
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace max::daemon {

struct KlogAction {
  bool write_snapshot = false;
  bool trigger_emergency_backup = false;
  bool severe_freeze = false;
  std::string crash_reason;
};

class KlogRingAnalyzer {
public:
  static constexpr size_t kDefaultRingCap = 128u * 1024u;
  static constexpr size_t kDefaultSnapshotCap = 32768u;

  explicit KlogRingAnalyzer(size_t ring_cap = kDefaultRingCap);

  KlogAction ingest(std::string_view chunk, std::time_t now);
  std::string tail(uint64_t since_seq, size_t max_bytes,
                   uint64_t &out_seq) const;
  std::vector<char> recent_snapshot(size_t max_bytes = kDefaultSnapshotCap) const;

  void clear();
  uint64_t total_seq() const { return total_seq_; }
  bool unmount_deadlock() const { return unmount_deadlock_; }
  const std::string &unmount_tid() const { return unmount_tid_; }
  const std::string &last_crash_reason() const { return last_crash_reason_; }
  crash_engine::KlogFaultSnapshot fault_snapshot(std::time_t now) const;

  static bool is_real_sigsegv(std::string_view s);
  static std::string detect_crash_reason(std::string_view s);
  static std::string extract_tid_from_chunk(std::string_view s);
  static int count_unmount_markers(std::string_view s);

private:
  void append_bytes(std::string_view chunk);

  size_t ring_cap_;
  std::vector<char> ring_;
  uint64_t total_seq_ = 0;
  std::time_t last_crash_ts_ = 0;
  std::time_t last_backup_ts_ = 0;
  std::time_t last_panic_ts_ = 0;
  std::time_t last_gpu_hang_ts_ = 0;
  std::time_t last_shellcore_freeze_ts_ = 0;
  std::time_t last_app_crash_ts_ = 0;
  std::time_t last_usb_cam_ts_ = 0;
  std::time_t unmount_win_ts_ = 0;
  int unmount_win_hits_ = 0;
  bool unmount_deadlock_ = false;
  std::string unmount_tid_;
  std::string last_crash_reason_;
  std::string carry_;
};

} // namespace max::daemon
