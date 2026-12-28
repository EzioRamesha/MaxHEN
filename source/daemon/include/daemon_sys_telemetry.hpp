/* Copyright (C) 2026 MaxHEN
 *
 * Zero-allocation streaming telemetry for PS5 clocks (FAN BAPM),
 * kernel VM stats, power mode, and per-game thermal peak/cooling suggestions.
 */
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace max::daemon::telemetry {

struct ClocksSnapshot {
  bool valid = false;
  std::array<uint16_t, 8> cpu_mhz{};
  uint16_t gfx_mhz = 0;
  uint16_t fclk_mhz = 0;
  uint16_t uclk_mhz = 0;
  uint8_t halt = 0;
  char pcie_gen[12]{};
  bool bapm_on = false;
  uint64_t seen_ms = 0;
};

struct VmStatsSnapshot {
  bool valid = false;
  double rss_mb = 0.0;
  double kernel_mb = 0.0;
  double wire_mb = 0.0;
  double swap_mb = 0.0;
  int pt_cpu_used = 0;
  int pt_cpu_total = 0;
  int pt_gpu_used = 0;
  int pt_gpu_total = 0;
  char power_mode[48]{};
  uint64_t seen_ms = 0;
};

struct GameThermalPeak {
  bool valid = false;
  char tid[16]{};
  int peak_cpu_c = 0;
  int peak_soc_c = 0;
  int suggested_threshold_c = 68;
  const char *suggestion_label = "Balanced";
};

/** Feed raw /dev/klog bytes into the streaming parser (thread-safe). */
void ingest_klog_chunk(std::string_view chunk) noexcept;

/** Record live thermal sample for active game TID (or "" when on Home). */
void record_thermal_sample(std::string_view tid, int cpu_c, int soc_c) noexcept;

ClocksSnapshot clocks_snapshot() noexcept;
VmStatsSnapshot vm_snapshot() noexcept;
GameThermalPeak thermal_peak_snapshot() noexcept;

/** Build JSON payload for GET /api/cooling/telemetry. */
std::string telemetry_json(int cpu_c, int soc_c, int fan_pct,
                           bool guard_active, bool night_active,
                           bool selftest_active);

} // namespace max::daemon::telemetry
