/* Host tests for the pure KlogRingAnalyzer module. */
#include "test_harness.h"

#include "atomic_fs.hpp"
#include "daemon_freeze_watchdog.hpp"
#include "klog_ring_analyzer.hpp"

#include <cstdio>
#include <string>
#include <unistd.h>

namespace {

using namespace max::daemon;

int test_ring_wraparound_and_tail(void) {
  KlogRingAnalyzer klog(16);
  uint64_t seq = 0;
  (void)klog.ingest("0123456789", 100);
  const std::string t1 = klog.tail(0, 64, seq);
  TEST_ASSERT_STREQ("0123456789", t1.c_str());
  TEST_ASSERT_EQ_U64(10u, seq);

  (void)klog.ingest("abcdefghij", 101); // total=20, ring keeps last 16: "456789abcdefghij"
  const std::string t2 = klog.tail(10, 64, seq);
  TEST_ASSERT_STREQ("abcdefghij", t2.c_str());
  TEST_ASSERT_EQ_U64(20u, seq);

  const std::string t3 = klog.tail(0, 8, seq);
  TEST_ASSERT_STREQ("cdefghij", t3.c_str());
  TEST_ASSERT_EQ_U64(20u, seq);
  return 0;
}

int test_sigsegv_normal_filter_and_cooldowns(void) {
  KlogRingAnalyzer klog(1024);

  // "SIGSEGV ... normal" must be ignored.
  const KlogAction benign =
      klog.ingest("process exited with SIGSEGV (normal shutdown)\n", 1000);
  TEST_ASSERT_TRUE(!benign.write_snapshot);
  TEST_ASSERT_TRUE(!benign.trigger_emergency_backup);

  // Real SIGSEGV triggers both snapshot and backup at t=1000.
  const KlogAction real = klog.ingest("SIGSEGV at 0x0 in game\n", 1000);
  TEST_ASSERT_TRUE(real.write_snapshot);
  TEST_ASSERT_TRUE(real.trigger_emergency_backup);
  TEST_ASSERT_STREQ("SIGSEGV", real.crash_reason.c_str());

  // Within 30s: both suppressed by cooldown.
  const KlogAction cool1 = klog.ingest("page fault in thread\n", 1020);
  TEST_ASSERT_TRUE(!cool1.write_snapshot);
  TEST_ASSERT_TRUE(!cool1.trigger_emergency_backup);

  // At +35s: snapshot allowed, backup still cooling down (<60s).
  const KlogAction cool2 = klog.ingest("kernel panic: oops\n", 1035);
  TEST_ASSERT_TRUE(cool2.write_snapshot);
  TEST_ASSERT_TRUE(!cool2.trigger_emergency_backup);
  TEST_ASSERT_TRUE(cool2.severe_freeze);

  // At +65s: backup allowed again.
  const KlogAction cool3 = klog.ingest("Fatal trap 12\n", 1065);
  TEST_ASSERT_TRUE(cool3.write_snapshot);
  TEST_ASSERT_TRUE(cool3.trigger_emergency_backup);
  TEST_ASSERT_TRUE(cool3.severe_freeze);
  return 0;
}

int test_pfs_unmount_sliding_window(void) {
  KlogRingAnalyzer klog(4096);
  std::string burst;
  for (int i = 0; i < 6; ++i)
    burst += "ppr_pfs_unmount() PPSA01234\n";

  // 6 hits < 12: no deadlock yet.
  const KlogAction a1 = klog.ingest(burst, 2000);
  TEST_ASSERT_TRUE(!klog.unmount_deadlock());
  TEST_ASSERT_TRUE(!a1.write_snapshot);

  // +6 hits within 5s (total 12): deadlock detected with TID!
  const KlogAction a2 = klog.ingest(burst, 2003);
  TEST_ASSERT_TRUE(klog.unmount_deadlock());
  TEST_ASSERT_STREQ("PPSA01234", klog.unmount_tid().c_str());
  TEST_ASSERT_STREQ("PFS unmount deadlock (PPSA01234)",
                    a2.crash_reason.c_str());
  TEST_ASSERT_TRUE(!a2.severe_freeze);

  // +18 more hits within same 5s window (total 30): severe_freeze!
  std::string big_burst = burst + burst + burst;
  const KlogAction a3 = klog.ingest(big_burst, 2005);
  TEST_ASSERT_TRUE(a3.severe_freeze);
  return 0;
}

int test_freeze_policy_ingame_and_sleep_guards(void) {
  using namespace max::daemon::freeze_watchdog;
  FreezePolicy p;

  // Before first ShellUI beat: never false-trigger even if time advances.
  TEST_ASSERT_TRUE(!p.evaluate({1000, true, false, true, 0, false, 0}).triggered);
  TEST_ASSERT_TRUE(!p.evaluate({30000, true, false, true, 0, false, 0}).triggered);

  // First live heartbeat seen at t=31000.
  TEST_ASSERT_TRUE(!p.evaluate({31000, true, false, true, 31000, true, 0}).triggered);

  // Stalls from t=32000; 17.999s is still below 18s threshold.
  TEST_ASSERT_TRUE(!p.evaluate({32000, true, false, true, 31000, false, 0}).triggered);
  TEST_ASSERT_TRUE(!p.evaluate({49999, true, false, true, 31000, false, 0}).triggered);

  // Rest mode resets stall timers cleanly.
  TEST_ASSERT_TRUE(!p.evaluate({50000, true, true, true, 31000, false, 0}).triggered);
  TEST_ASSERT_TRUE(!p.evaluate({51000, true, false, true, 31000, false, 0}).triggered);
  TEST_ASSERT_TRUE(!p.evaluate({68000, true, false, true, 31000, false, 0}).triggered);

  // At >= 18s after resume while in-game & stalled -> triggers!
  const FreezeEvalResult r1 =
      p.evaluate({69000, true, false, true, 31000, false, 0});
  TEST_ASSERT_TRUE(r1.triggered);
  TEST_ASSERT_TRUE(r1.reason.find("In-game") != std::string::npos);

  // VFS deadlock >= 8s triggers immediately.
  p.reset();
  const FreezeEvalResult r2 =
      p.evaluate({10000, true, false, false, 0, false, 8000});
  TEST_ASSERT_TRUE(r2.triggered);
  TEST_ASSERT_TRUE(r2.reason.find("VFS") != std::string::npos);
  return 0;
}

int test_atomic_write_file_roundtrip(void) {
  const std::string path =
      "/tmp/maxhen_atomic_test_" + std::to_string(static_cast<long>(::getpid())) +
      ".cfg";
  TEST_ASSERT_TRUE(max::daemon::atomic_write_string(path, "hello=1\n"));
  TEST_ASSERT_TRUE(max::daemon::atomic_write_string(path, "hello=2\n"));
  FILE *fp = std::fopen(path.c_str(), "rb");
  TEST_ASSERT_TRUE(fp != nullptr);
  char buf[32]{};
  const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
  std::fclose(fp);
  TEST_ASSERT_EQ_U64(8u, static_cast<uint64_t>(n));
  TEST_ASSERT_STREQ("hello=2\n", buf);
  (void)::unlink(path.c_str());
  const std::string leftover =
      path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
  TEST_ASSERT_TRUE(::access(leftover.c_str(), F_OK) != 0);
  return 0;
}

} // namespace

extern "C" int test_klog_ring_analyzer_suite(void) {
  int fails = 0;
  fails += max_test_run("klog_ring_analyzer.ring_wraparound_and_tail",
                        test_ring_wraparound_and_tail);
  fails += max_test_run("klog_ring_analyzer.sigsegv_normal_filter_and_cooldowns",
                        test_sigsegv_normal_filter_and_cooldowns);
  fails += max_test_run("klog_ring_analyzer.pfs_unmount_sliding_window",
                        test_pfs_unmount_sliding_window);
  fails += max_test_run("klog_ring_analyzer.freeze_policy_ingame_and_sleep_guards",
                        test_freeze_policy_ingame_and_sleep_guards);
  fails += max_test_run("klog_ring_analyzer.atomic_write_file_roundtrip",
                        test_atomic_write_file_roundtrip);
  return fails;
}
