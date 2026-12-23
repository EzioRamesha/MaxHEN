#pragma once

#include "crash_detection_engine.hpp"
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>

namespace max::daemon::klog {

bool start() noexcept;
void stop() noexcept;

void set_tcp_enabled(bool enabled) noexcept;
bool is_tcp_enabled() noexcept;
bool is_klog_open() noexcept;

std::string tail(uint64_t since_seq, size_t max_bytes, uint64_t &out_seq);
std::string capture_crash_snapshot(const std::string &reason);

bool unmount_deadlock_active() noexcept;
std::string unmount_deadlock_tid();
std::string last_crash_reason();
std::time_t last_crash_ts() noexcept;
max::daemon::crash_engine::KlogFaultSnapshot snapshot_fault_flags() noexcept;
void set_emergency_backup_callback(void (*cb)(const char *reason,
                                          bool severe_freeze)) noexcept;

} // namespace max::daemon::klog
