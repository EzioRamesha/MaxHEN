/* Host tests for the pure KlogRingAnalyzer module. */
#include "test_harness.h"

#include "klog_ring_analyzer.hpp"

#include <string>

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

} // namespace

extern "C" int test_klog_ring_analyzer_suite(void) {
  int fails = 0;
  fails += max_test_run("klog_ring_analyzer.ring_wraparound_and_tail",
                        test_ring_wraparound_and_tail);
  fails += max_test_run("klog_ring_analyzer.sigsegv_normal_filter_and_cooldowns",
                        test_sigsegv_normal_filter_and_cooldowns);
  fails += max_test_run("klog_ring_analyzer.pfs_unmount_sliding_window",
                        test_pfs_unmount_sliding_window);
  return fails;
}
