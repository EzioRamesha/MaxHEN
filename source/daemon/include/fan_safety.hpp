/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Pure, testable PS5/PS4 /dev/icc_fan autoservo safety primitives:
 *  - 28-byte GET-modify-SET-GET with ICC result byte checks (buf[0..1])
 *  - Learned stock target validation & safe restore
 *  - Consecutive I/O failure circuit breaker
 *  - Extended-state (0xC0148F09) Q10 fan duty % decoding
 *  - Multi-tick [fan-guard] (85 C x3 / 78 C) + immediate >= 88 C emergency floor
 */
#pragma once

#include <cstddef>
#include <cstdint>

namespace max::daemon::fan {

inline constexpr unsigned long kIoctlSetAutoServo = 0xC01C8F07UL;
inline constexpr unsigned long kIoctlGetAutoServo = 0xC01C8F08UL;
inline constexpr unsigned long kIoctlGetExtState = 0xC0148F09UL;
inline constexpr size_t kAutoServoBufSize = 28;
inline constexpr size_t kExtStateBufSize = 20;
inline constexpr int kMaxConsecutiveIoFailures = 5;
inline constexpr int kStockFallbackCelsius = 91;
inline constexpr int kEmergencyImmediateCelsius = 88;
inline constexpr int kGuardEnterCelsius = 85;
inline constexpr int kGuardExitCelsius = 78;
inline constexpr int kGuardConfirmTicks = 3;
inline constexpr int kEmergencyTargetCelsius = 45;

enum class AutoServoWriteStatus {
  Ok,
  NoopAlreadySet,
  GetFailed,
  SetFailed,
  ReadbackFailed,
  ReadbackMismatch,
};

struct IccTransport {
  int (*ioctl_fn)(int fd, unsigned long req, void *arg) = nullptr;
};

/// Returns true when a raw Q8 (1/256 C) target read from /dev/icc_fan looks
/// like a plausible factory/stock target (60..95 C, whole degree).
[[nodiscard]] bool is_valid_stock_c256(uint32_t c256) noexcept;

/// Decodes the 32-bit little-endian Q8 target temperature at bytes 4..7.
[[nodiscard]] uint32_t decode_target_c256(const uint8_t buf[kAutoServoBufSize]) noexcept;

/// Encodes a Q8 target temperature into bytes 4..7 while preserving all other bytes.
void encode_target_c256(uint8_t buf[kAutoServoBufSize], uint32_t c256) noexcept;

/// Performs a safe GET -> preserve other 26 bytes -> SET -> GET readback verify.
/// If `learned_stock_c256` is non-null and currently 0, records a valid stock
/// target observed during the initial GET before overriding.
[[nodiscard]] AutoServoWriteStatus write_autoservo_target(
    int fd, int target_celsius, const IccTransport &transport,
    uint32_t *learned_stock_c256 = nullptr,
    uint32_t *observed_readback_c256 = nullptr) noexcept;

/// Decodes fan duty percentage (0..100) from a 20-byte 0xC0148F09 response.
/// Returns 0 if ICC result bytes [0..1] are non-zero.
[[nodiscard]] int decode_ext_fan_pct(const uint8_t ext[kExtStateBufSize]) noexcept;

struct ThermalGuardState {
  bool active = false;
  int hot_streak = 0;

  void reset() noexcept {
    active = false;
    hot_streak = 0;
  }

  /// Updates guard state with the latest max(cpu_c, soc_c).
  /// - >= 88 C triggers emergency cooling immediately (0-tick delay).
  /// - >= 85 C triggers after 3 consecutive ticks (6 s).
  /// - < 78 C clears emergency cooling.
  [[nodiscard]] bool update(int live_temp_c) noexcept;
};

struct IoFailureBreaker {
  int consecutive_failures = 0;
  bool tripped = false;

  void record_success() noexcept {
    consecutive_failures = 0;
    tripped = false;
  }

  /// Returns true on the exact transition into tripped state.
  [[nodiscard]] bool record_failure() noexcept {
    if (consecutive_failures < kMaxConsecutiveIoFailures)
      ++consecutive_failures;
    if (!tripped && consecutive_failures >= kMaxConsecutiveIoFailures) {
      tripped = true;
      return true;
    }
    return false;
  }

  void reset() noexcept {
    consecutive_failures = 0;
    tripped = false;
  }
};

} // namespace max::daemon::fan
