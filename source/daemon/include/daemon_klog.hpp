#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace max::daemon::klog {

bool start() noexcept;
void stop() noexcept;

void set_tcp_enabled(bool enabled) noexcept;
bool is_tcp_enabled() noexcept;
bool is_klog_open() noexcept;

std::string tail(uint64_t since_seq, size_t max_bytes, uint64_t &out_seq);
std::string capture_crash_snapshot(const std::string &reason);

} // namespace max::daemon::klog
