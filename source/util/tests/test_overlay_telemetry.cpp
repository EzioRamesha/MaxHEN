/* Host tests for DceSource (injected ioctl seam) and pure overlay telemetry formatting. */
#include "test_harness.h"

#include "overlay_telemetry.hpp"
#include <max/fps_dce.hpp>

#include <cerrno>
#include <cstdint>
#include <cstring>

namespace {

struct FakeDceState {
  int open_rc = 42;
  int open_errno = 0;
  int close_calls = 0;
  int ioctl_calls = 0;
  bool require_phu_abi = false;
  bool fail_ebadf = false;
  uint64_t flips = 12345;
};

FakeDceState g_fake{};

int fake_open(const char *, int) {
  if (g_fake.open_rc < 0)
    errno = g_fake.open_errno;
  return g_fake.open_rc;
}

int fake_close(int) {
  ++g_fake.close_calls;
  return 0;
}

int fake_ioctl(int, unsigned long req, void *arg_ptr) {
  ++g_fake.ioctl_calls;
  if (g_fake.fail_ebadf) {
    errno = EBADF;
    return -1;
  }
  if (g_fake.require_phu_abi && req == 0x0000000080308217UL) {
    errno = EINVAL;
    return -1;
  }
  struct DceArg {
    uint64_t selector;
    uint64_t mask;
    uint64_t output;
    uint64_t reserved[3];
  };
  auto *arg = static_cast<DceArg *>(arg_ptr);
  auto *out = reinterpret_cast<unsigned char *>(arg->output);
  std::memcpy(out + 8, &g_fake.flips, sizeof(g_fake.flips));
  return 0;
}

int test_dce_source_abi_fallback_and_ebadf(void) {
  g_fake = FakeDceState{};
  g_fake.require_phu_abi = true;
  g_fake.flips = 777;

  max::fps::DceSource dce(fake_open, fake_close, fake_ioctl);
  uint64_t count = 0;
  max::fps::DceSampleStatus st = max::fps::DceSampleStatus::NotAttempted;
  TEST_ASSERT_TRUE(dce.sample(&count, &st));
  TEST_ASSERT_EQ_U64(777u, count);
  TEST_ASSERT_STREQ("phu-sign-extended", dce.request_abi_name());
  TEST_ASSERT_EQ_INT(2, g_fake.ioctl_calls); // 1 EINVAL + 1 PHU retry

  // Second sample uses cached PHU ABI directly (1 ioctl call).
  g_fake.flips = 800;
  TEST_ASSERT_TRUE(dce.sample(&count, &st));
  TEST_ASSERT_EQ_U64(800u, count);
  TEST_ASSERT_EQ_INT(3, g_fake.ioctl_calls);

  // EBADF closes fd for clean recovery.
  g_fake.fail_ebadf = true;
  TEST_ASSERT_TRUE(!dce.sample(&count, &st));
  TEST_ASSERT_TRUE(!dce.is_open());
  TEST_ASSERT_EQ_INT(1, g_fake.close_calls);
  return 0;
}

int test_dce_source_eperm_latches_unavailable(void) {
  g_fake = FakeDceState{};
  g_fake.open_rc = -1;
  g_fake.open_errno = EPERM;

  max::fps::DceSource dce(fake_open, fake_close, fake_ioctl);
  uint64_t count = 0;
  max::fps::DceSampleStatus st = max::fps::DceSampleStatus::NotAttempted;
  TEST_ASSERT_TRUE(!dce.sample(&count, &st));
  TEST_ASSERT_TRUE(dce.unavailable());
  TEST_ASSERT_EQ_INT(static_cast<int>(max::fps::DceSampleStatus::Unavailable),
                     static_cast<int>(st));
  return 0;
}

int test_overlay_telemetry_formatting(void) {
  char buf[32]{};
  max::shellui::format_fps_value(59.94f, true, buf, sizeof(buf));
  TEST_ASSERT_STREQ("59.9", buf);
  max::shellui::format_fps_value(120.4f, true, buf, sizeof(buf));
  TEST_ASSERT_STREQ("120", buf);
  max::shellui::format_fps_value(0.0f, false, buf, sizeof(buf));
  TEST_ASSERT_STREQ("--", buf);

  max::shellui::format_temp_value(50, false, buf, sizeof(buf));
  TEST_ASSERT_STREQ("50C", buf);
  max::shellui::format_temp_value(50, true, buf, sizeof(buf));
  TEST_ASSERT_STREQ("122F", buf);
  max::shellui::format_temp_value(-1, false, buf, sizeof(buf));
  TEST_ASSERT_STREQ("--", buf);

  max::shellui::format_clock_mhz(2233, buf, sizeof(buf));
  TEST_ASSERT_STREQ("2233MHz", buf);
  max::shellui::format_power_watts(142.3f, buf, sizeof(buf));
  TEST_ASSERT_STREQ("142W", buf);
  max::shellui::format_ram_gb(8.5f, 16.0f, buf, sizeof(buf));
  TEST_ASSERT_STREQ("8.5/16GB", buf);
  return 0;
}

} // namespace

extern "C" int test_overlay_telemetry_suite(void) {
  int fails = 0;
  fails += max_test_run("overlay_telemetry.dce_source_abi_fallback_and_ebadf",
                        test_dce_source_abi_fallback_and_ebadf);
  fails += max_test_run("overlay_telemetry.dce_source_eperm_latches_unavailable",
                        test_dce_source_eperm_latches_unavailable);
  fails += max_test_run("overlay_telemetry.formatting",
                        test_overlay_telemetry_formatting);
  return fails;
}
