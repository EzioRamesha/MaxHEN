/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Bridges the config schema to the logger.
 *
 * libmax_settings deliberately does not depend on libmax_platform, so the
 * level constants exist in both. This header is the one place that sees both
 * and is where the two are checked against each other.
 */

#pragma once

#include <max/log.h>
#include <max/settings.hpp>

namespace max {

static_assert(kLogLevelOff == static_cast<int>(MAX_LOG_OFF),
              "config log level drifted from max_log_level");
static_assert(kLogLevelError == static_cast<int>(MAX_LOG_ERROR),
              "config log level drifted from max_log_level");
static_assert(kLogLevelWarn == static_cast<int>(MAX_LOG_WARN),
              "config log level drifted from max_log_level");
static_assert(kLogLevelInfo == static_cast<int>(MAX_LOG_INFO),
              "config log level drifted from max_log_level");
static_assert(kLogLevelDebug == static_cast<int>(MAX_LOG_DEBUG),
              "config log level drifted from max_log_level");
static_assert(kLogLevelTrace == static_cast<int>(MAX_LOG_TRACE),
              "config log level drifted from max_log_level");
static_assert(kLogMaxBytesDefault ==
                  static_cast<int>(MAX_LOG_DEFAULT_MAX_BYTES),
              "config log cap drifted from MAX_LOG_DEFAULT_MAX_BYTES");
static_assert(kLogLevelDefault == static_cast<int>(MAX_LOG_DEFAULT_LEVEL),
              "config default log level drifted from MAX_LOG_DEFAULT_LEVEL");

/**
 * Apply the configured threshold and rotation cap to the logger.
 *
 * Levels stripped by MAX_LOG_COMPILE_LEVEL cannot be restored here — asking
 * for trace in a release build still yields info — so the effective level is
 * reported back for the caller to log. The cap has no such gate; it is clamped
 * to [kLogMaxBytesMin, kLogMaxBytesMax] and applied as-is.
 */
inline max_log_level apply_log_settings(const Settings &s) {
  max_log_level want = static_cast<max_log_level>(s.log_level);
  if (want > MAX_LOG_COMPILE_LEVEL) {
    want = static_cast<max_log_level>(MAX_LOG_COMPILE_LEVEL);
  }
  max_log_set_level(want);
  max_log_set_max_bytes(
      static_cast<size_t>(clamp_log_max_bytes(s.log_max_bytes)));
  return want;
}

} // namespace max
