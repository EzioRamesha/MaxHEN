/* Copyright (C) 2026 MaxHEN / LightningMods */

#include "fan_safety.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace max::daemon::fan {

bool is_valid_stock_c256(uint32_t c256) noexcept {
  return c256 >= 60u * 256u && c256 <= 95u * 256u && (c256 % 256u) == 0u;
}

uint32_t decode_target_c256(const uint8_t buf[kAutoServoBufSize]) noexcept {
  return static_cast<uint32_t>(buf[4]) |
         (static_cast<uint32_t>(buf[5]) << 8) |
         (static_cast<uint32_t>(buf[6]) << 16) |
         (static_cast<uint32_t>(buf[7]) << 24);
}

void encode_target_c256(uint8_t buf[kAutoServoBufSize], uint32_t c256) noexcept {
  buf[4] = static_cast<uint8_t>(c256 & 0xffu);
  buf[5] = static_cast<uint8_t>((c256 >> 8) & 0xffu);
  buf[6] = static_cast<uint8_t>((c256 >> 16) & 0xffu);
  buf[7] = static_cast<uint8_t>((c256 >> 24) & 0xffu);
}

AutoServoWriteStatus write_autoservo_target(
    int fd, int target_celsius, const IccTransport &transport,
    uint32_t *learned_stock_c256,
    uint32_t *observed_readback_c256) noexcept {
  if (!transport.ioctl_fn || fd < 0) {
    errno = EBADF;
    return AutoServoWriteStatus::GetFailed;
  }

  uint8_t data[kAutoServoBufSize] = {};
  data[2] = 0; // Primary CPU/APU autoservo channel
  if (transport.ioctl_fn(fd, kIoctlGetAutoServo, data) != 0 || data[0] != 0 ||
      data[1] != 0) {
    if (data[0] != 0 || data[1] != 0)
      errno = EIO;
    return AutoServoWriteStatus::GetFailed;
  }

  const uint32_t cur_c256 = decode_target_c256(data);
  if (learned_stock_c256 && *learned_stock_c256 == 0 &&
      is_valid_stock_c256(cur_c256)) {
    *learned_stock_c256 = cur_c256;
  }

  const uint32_t target_c256 = static_cast<uint32_t>(target_celsius) * 256u;
  if (cur_c256 == target_c256) {
    if (observed_readback_c256)
      *observed_readback_c256 = cur_c256;
    return AutoServoWriteStatus::NoopAlreadySet;
  }

  data[0] = 0;
  data[1] = 0;
  data[2] = 0;
  encode_target_c256(data, target_c256);
  if (transport.ioctl_fn(fd, kIoctlSetAutoServo, data) != 0 || data[0] != 0 ||
      data[1] != 0) {
    if (data[0] != 0 || data[1] != 0)
      errno = EIO;
    return AutoServoWriteStatus::SetFailed;
  }

  uint8_t verify[kAutoServoBufSize] = {};
  verify[2] = 0;
  if (transport.ioctl_fn(fd, kIoctlGetAutoServo, verify) != 0 ||
      verify[0] != 0 || verify[1] != 0) {
    if (verify[0] != 0 || verify[1] != 0)
      errno = EIO;
    return AutoServoWriteStatus::ReadbackFailed;
  }

  const uint32_t ver_c256 = decode_target_c256(verify);
  if (observed_readback_c256)
    *observed_readback_c256 = ver_c256;
  if (ver_c256 != target_c256) {
    errno = EIO;
    return AutoServoWriteStatus::ReadbackMismatch;
  }
  return AutoServoWriteStatus::Ok;
}

int decode_ext_fan_pct(const uint8_t ext[kExtStateBufSize]) noexcept {
  if (!ext || ext[0] != 0 || ext[1] != 0)
    return 0;
  const uint32_t duty_q10 =
      static_cast<uint32_t>(ext[12]) |
      (static_cast<uint32_t>(ext[13]) << 8) |
      (static_cast<uint32_t>(ext[14]) << 16) |
      (static_cast<uint32_t>(ext[15]) << 24);
  return std::clamp(static_cast<int>((duty_q10 * 100u + 512u) / 1024u), 0,
                    100);
}

bool ThermalGuardState::update(int live_temp_c) noexcept {
  if (live_temp_c >= kEmergencyImmediateCelsius) {
    hot_streak = kGuardConfirmTicks;
    active = true;
    return true;
  }
  if (live_temp_c >= kGuardEnterCelsius) {
    if (++hot_streak >= kGuardConfirmTicks)
      active = true;
  } else {
    hot_streak = 0;
    if (live_temp_c > 0 && live_temp_c < kGuardExitCelsius)
      active = false;
  }
  return active;
}

} // namespace max::daemon::fan
