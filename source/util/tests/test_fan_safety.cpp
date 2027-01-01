/* Host unit tests for PS5/PS4 /dev/icc_fan autoservo safety primitives. */
#include "test_harness.h"

#include "fan_safety.hpp"

#include <cerrno>
#include <cstdint>
#include <cstring>

namespace {

using namespace max::daemon::fan;

struct FakeIccState {
  uint8_t hw_blob[kAutoServoBufSize] = {};
  int get_calls = 0;
  int set_calls = 0;
  int fail_get_rc = 0;
  int fail_set_rc = 0;
  uint8_t icc_get_err0 = 0;
  uint8_t icc_get_err1 = 0;
  uint8_t icc_set_err0 = 0;
  uint8_t icc_set_err1 = 0;
  bool force_readback_mismatch = false;
  bool fail_second_get = false;
  uint8_t last_set_blob[kAutoServoBufSize] = {};
};

FakeIccState g_icc{};

void reset_fake_icc(uint32_t initial_c256 = 91u * 256u) {
  g_icc = FakeIccState{};
  for (size_t i = 0; i < kAutoServoBufSize; ++i)
    g_icc.hw_blob[i] = static_cast<uint8_t>(0xA0u + i);
  g_icc.hw_blob[0] = 0;
  g_icc.hw_blob[1] = 0;
  g_icc.hw_blob[2] = 0;
  g_icc.hw_blob[3] = 0x55;
  encode_target_c256(g_icc.hw_blob, initial_c256);
}

int fake_icc_ioctl(int, unsigned long req, void *arg) {
  auto *buf = static_cast<uint8_t *>(arg);
  if (req == kIoctlGetAutoServo) {
    ++g_icc.get_calls;
    if (g_icc.fail_second_get && g_icc.get_calls >= 2) {
      errno = EIO;
      return -1;
    }
    if (g_icc.fail_get_rc != 0) {
      errno = EIO;
      return g_icc.fail_get_rc;
    }
    std::memcpy(buf, g_icc.hw_blob, kAutoServoBufSize);
    buf[0] = g_icc.icc_get_err0;
    buf[1] = g_icc.icc_get_err1;
    return 0;
  }
  if (req == kIoctlSetAutoServo) {
    ++g_icc.set_calls;
    std::memcpy(g_icc.last_set_blob, buf, kAutoServoBufSize);
    if (g_icc.fail_set_rc != 0) {
      errno = EIO;
      return g_icc.fail_set_rc;
    }
    buf[0] = g_icc.icc_set_err0;
    buf[1] = g_icc.icc_set_err1;
    if (g_icc.icc_set_err0 == 0 && g_icc.icc_set_err1 == 0) {
      std::memcpy(g_icc.hw_blob, buf, kAutoServoBufSize);
      if (g_icc.force_readback_mismatch)
        encode_target_c256(g_icc.hw_blob, 91u * 256u);
    }
    return 0;
  }
  errno = ENOTTY;
  return -1;
}

int test_get_modify_set_verify_preserves_other_bytes(void) {
  reset_fake_icc(91u * 256u);
  IccTransport tr{fake_icc_ioctl};
  uint32_t learned_stock = 0;
  uint32_t readback = 0;

  const auto st = write_autoservo_target(3, 72, tr, &learned_stock, &readback);
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::Ok),
                     static_cast<int>(st));
  TEST_ASSERT_EQ_INT(2, g_icc.get_calls);
  TEST_ASSERT_EQ_INT(1, g_icc.set_calls);
  TEST_ASSERT_EQ_U64(91u * 256u, learned_stock);
  TEST_ASSERT_EQ_U64(72u * 256u, readback);

  // Verify all non-target bytes [3] and [8..27] were preserved untouched.
  TEST_ASSERT_EQ_INT(0x55, g_icc.last_set_blob[3]);
  for (size_t i = 8; i < kAutoServoBufSize; ++i) {
    TEST_ASSERT_EQ_INT(static_cast<int>(0xA0u + i),
                       static_cast<int>(g_icc.last_set_blob[i]));
  }

  // Second call at same target should short-circuit as NoopAlreadySet without SET.
  const auto st2 = write_autoservo_target(3, 72, tr, &learned_stock, &readback);
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::NoopAlreadySet),
                     static_cast<int>(st2));
  TEST_ASSERT_EQ_INT(1, g_icc.set_calls);
  return 0;
}

int test_icc_result_bytes_reject_silent_refusal(void) {
  reset_fake_icc(91u * 256u);
  IccTransport tr{fake_icc_ioctl};

  // GET ioctl returns 0, but ICC result bytes [0..1] are non-zero.
  g_icc.icc_get_err0 = 1;
  auto st = write_autoservo_target(3, 70, tr);
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::GetFailed),
                     static_cast<int>(st));
  TEST_ASSERT_EQ_INT(0, g_icc.set_calls);

  // SET ioctl returns 0, but ICC result bytes [0..1] are non-zero.
  reset_fake_icc(91u * 256u);
  g_icc.icc_set_err1 = 2;
  st = write_autoservo_target(3, 70, tr);
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::SetFailed),
                     static_cast<int>(st));
  return 0;
}

int test_readback_mismatch_and_failure_detected(void) {
  reset_fake_icc(91u * 256u);
  IccTransport tr{fake_icc_ioctl};
  uint32_t readback = 0;

  g_icc.force_readback_mismatch = true;
  auto st = write_autoservo_target(3, 68, tr, nullptr, &readback);
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::ReadbackMismatch),
                     static_cast<int>(st));
  TEST_ASSERT_EQ_U64(91u * 256u, readback);

  reset_fake_icc(91u * 256u);
  g_icc.fail_second_get = true;
  st = write_autoservo_target(3, 68, tr);
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::ReadbackFailed),
                     static_cast<int>(st));
  return 0;
}

int test_stock_validation_and_learning(void) {
  TEST_ASSERT_TRUE(is_valid_stock_c256(91u * 256u));
  TEST_ASSERT_TRUE(is_valid_stock_c256(86u * 256u));
  TEST_ASSERT_TRUE(is_valid_stock_c256(69u * 256u));
  TEST_ASSERT_TRUE(!is_valid_stock_c256(0u));
  TEST_ASSERT_TRUE(!is_valid_stock_c256(45u * 256u));
  TEST_ASSERT_TRUE(!is_valid_stock_c256(100u * 256u));
  TEST_ASSERT_TRUE(!is_valid_stock_c256(75u * 256u + 128u)); // fractional rejected

  // Once learned (e.g., 86 C), subsequent overrides do not overwrite it.
  reset_fake_icc(86u * 256u);
  IccTransport tr{fake_icc_ioctl};
  uint32_t learned = 0;
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::Ok),
                     static_cast<int>(write_autoservo_target(3, 70, tr, &learned)));
  TEST_ASSERT_EQ_U64(86u * 256u, learned);
  TEST_ASSERT_EQ_INT(static_cast<int>(AutoServoWriteStatus::Ok),
                     static_cast<int>(write_autoservo_target(3, 65, tr, &learned)));
  TEST_ASSERT_EQ_U64(86u * 256u, learned);
  return 0;
}

int test_thermal_guard_hysteresis_and_immediate_88c(void) {
  ThermalGuardState guard{};
  // 85 C requires 3 consecutive ticks before triggering.
  TEST_ASSERT_TRUE(!guard.update(85));
  TEST_ASSERT_TRUE(!guard.update(86));
  TEST_ASSERT_TRUE(guard.update(85));
  // Stays active down to 78 C (hysteresis).
  TEST_ASSERT_TRUE(guard.update(80));
  TEST_ASSERT_TRUE(guard.update(78));
  // Clears below 78 C.
  TEST_ASSERT_TRUE(!guard.update(77));

  // >= 88 C triggers IMMEDIATELY with 0-tick delay.
  guard.reset();
  TEST_ASSERT_TRUE(guard.update(88));
  TEST_ASSERT_TRUE(guard.active);
  return 0;
}

int test_io_failure_breaker(void) {
  IoFailureBreaker brk{};
  for (int i = 0; i < kMaxConsecutiveIoFailures - 1; ++i) {
    TEST_ASSERT_TRUE(!brk.record_failure());
    TEST_ASSERT_TRUE(!brk.tripped);
  }
  TEST_ASSERT_TRUE(brk.record_failure());
  TEST_ASSERT_TRUE(brk.tripped);
  // Subsequent failures stay tripped without re-firing transition.
  TEST_ASSERT_TRUE(!brk.record_failure());
  TEST_ASSERT_TRUE(brk.tripped);

  brk.record_success();
  TEST_ASSERT_TRUE(!brk.tripped);
  TEST_ASSERT_EQ_INT(0, brk.consecutive_failures);
  return 0;
}

int test_ext_fan_pct_q10_decoding(void) {
  uint8_t ext[kExtStateBufSize] = {};
  auto set_q10 = [&](uint32_t q10) {
    ext[12] = static_cast<uint8_t>(q10 & 0xffu);
    ext[13] = static_cast<uint8_t>((q10 >> 8) & 0xffu);
    ext[14] = static_cast<uint8_t>((q10 >> 16) & 0xffu);
    ext[15] = static_cast<uint8_t>((q10 >> 24) & 0xffu);
  };
  set_q10(0);
  TEST_ASSERT_EQ_INT(0, decode_ext_fan_pct(ext));
  set_q10(256);
  TEST_ASSERT_EQ_INT(25, decode_ext_fan_pct(ext));
  set_q10(512);
  TEST_ASSERT_EQ_INT(50, decode_ext_fan_pct(ext));
  set_q10(1024);
  TEST_ASSERT_EQ_INT(100, decode_ext_fan_pct(ext));
  set_q10(2048);
  TEST_ASSERT_EQ_INT(100, decode_ext_fan_pct(ext));

  // ICC error bytes -> 0%.
  ext[0] = 1;
  TEST_ASSERT_EQ_INT(0, decode_ext_fan_pct(ext));
  return 0;
}

} // namespace

extern "C" int test_fan_safety_suite(void) {
  int failures = 0;
  failures += max_test_run("fan_safety_get_modify_set_verify",
                           test_get_modify_set_verify_preserves_other_bytes);
  failures += max_test_run("fan_safety_icc_result_bytes",
                           test_icc_result_bytes_reject_silent_refusal);
  failures += max_test_run("fan_safety_readback_mismatch",
                           test_readback_mismatch_and_failure_detected);
  failures += max_test_run("fan_safety_stock_validation",
                           test_stock_validation_and_learning);
  failures += max_test_run("fan_safety_thermal_guard",
                           test_thermal_guard_hysteresis_and_immediate_88c);
  failures += max_test_run("fan_safety_io_failure_breaker",
                           test_io_failure_breaker);
  failures += max_test_run("fan_safety_ext_fan_pct_q10",
                           test_ext_fan_pct_q10_decoding);
  return failures;
}
