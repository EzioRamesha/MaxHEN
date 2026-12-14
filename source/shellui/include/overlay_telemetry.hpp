/* Copyright (C) 2026 MaxHEN
 *
 * Pure overlay telemetry value struct (TelemetrySample) and formatters.
 * Separates PS5 kernel telemetry sampling from C/F conversion and string formatting.
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace max::shellui {

struct TelemetrySample {
  float fps = 0.0f;
  bool fps_valid = false;
  int cpu_temp_c = -1;
  int soc_temp_c = -1;
  int cpu_mhz = 0;
  int gpu_mhz = 0;
  int fan_duty_pct = -1;
  float power_watts = -1.0f;
  float ram_used_gb = -1.0f;
  float ram_total_gb = -1.0f;
};

void format_fps_value(float fps, bool valid, char *buf, size_t buf_sz);
void format_temp_value(int temp_c, bool fahrenheit, char *buf, size_t buf_sz);
void format_clock_mhz(int mhz, char *buf, size_t buf_sz);
void format_power_watts(float watts, char *buf, size_t buf_sz);
void format_ram_gb(float used_gb, float total_gb, char *buf, size_t buf_sz);

} // namespace max::shellui
