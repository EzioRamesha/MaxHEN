/* Copyright (C) 2026 MaxHEN
 *
 * Pure overlay telemetry formatting implementation.
 */
#include "overlay_telemetry.hpp"

#include <cstdio>

namespace max::shellui {

void format_fps_value(float fps, bool valid, char *buf, size_t buf_sz) {
  if (!buf || buf_sz == 0)
    return;
  if (!valid || fps < 1.0f) {
    std::snprintf(buf, buf_sz, "--");
    return;
  }
  if (fps >= 100.0f)
    std::snprintf(buf, buf_sz, "%.0f", fps);
  else
    std::snprintf(buf, buf_sz, "%.1f", fps);
}

void format_temp_value(int temp_c, bool fahrenheit, char *buf, size_t buf_sz) {
  if (!buf || buf_sz == 0)
    return;
  if (temp_c < 0 || temp_c > 150) {
    std::snprintf(buf, buf_sz, "--");
    return;
  }
  if (fahrenheit) {
    const int f = (temp_c * 9) / 5 + 32;
    std::snprintf(buf, buf_sz, "%dF", f);
  } else {
    std::snprintf(buf, buf_sz, "%dC", temp_c);
  }
}

void format_clock_mhz(int mhz, char *buf, size_t buf_sz) {
  if (!buf || buf_sz == 0)
    return;
  if (mhz <= 0) {
    std::snprintf(buf, buf_sz, "--");
    return;
  }
  std::snprintf(buf, buf_sz, "%dMHz", mhz);
}

void format_power_watts(float watts, char *buf, size_t buf_sz) {
  if (!buf || buf_sz == 0)
    return;
  if (watts < 0.0f) {
    std::snprintf(buf, buf_sz, "--");
    return;
  }
  std::snprintf(buf, buf_sz, "%.0fW", watts);
}

void format_ram_gb(float used_gb, float total_gb, char *buf, size_t buf_sz) {
  if (!buf || buf_sz == 0)
    return;
  if (used_gb < 0.0f || total_gb <= 0.0f) {
    std::snprintf(buf, buf_sz, "--");
    return;
  }
  std::snprintf(buf, buf_sz, "%.1f/%.0fGB", used_gb, total_gb);
}

} // namespace max::shellui
