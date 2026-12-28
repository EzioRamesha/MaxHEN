/* Host tests for the pure KlogRingAnalyzer module. */
#include "test_harness.h"

#include "atomic_fs.hpp"
#include "crash_detection_engine.hpp"
#include "daemon_freeze_watchdog.hpp"
#include "klog_ring_analyzer.hpp"
#include "daemon_sys_telemetry.hpp"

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

  // After >5s window expires, a single normal unmount must reset unmount_deadlock_
  const KlogAction a4 = klog.ingest("ppr_pfs_unmount()\n", 2015);
  TEST_ASSERT_TRUE(!a4.severe_freeze);
  TEST_ASSERT_TRUE(!klog.unmount_deadlock());
  TEST_ASSERT_TRUE(!klog.fault_snapshot(2015).unmount_deadlock);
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

int test_crash_engine_false_positive_vs_real_deadlock(void) {
  using namespace max::daemon::crash_engine;
  CrashDetectionEngine eng;

  // 1. Mid-game FMV cutscene / loading screen: 60s render pause alone must NOT poweroff!
  CrashSignals cutscene{};
  cutscene.now_ms = 1000;
  cutscene.big_app_running = true;
  cutscene.game_render_live = true;
  TEST_ASSERT_TRUE(eng.evaluate(cutscene).tier == CrashTier::Healthy);

  cutscene.now_ms = 2000;
  cutscene.game_render_live = false;
  TEST_ASSERT_TRUE(eng.evaluate(cutscene).tier == CrashTier::Healthy);

  cutscene.now_ms = 62000;
  const CrashDecision d_cut = eng.evaluate(cutscene);
  TEST_ASSERT_TRUE(d_cut.tier == CrashTier::Warning);
  TEST_ASSERT_TRUE(!d_cut.trigger_poweroff);
  TEST_ASSERT_TRUE(d_cut.suppressed_false_positives >= 1);

  // 2. USB CAM unplug error must NOT poweroff.
  eng.reset();
  CrashSignals usb{};
  usb.now_ms = 5000;
  usb.klog.usb_cam_error = true;
  const CrashDecision d_usb = eng.evaluate(usb);
  TEST_ASSERT_TRUE(d_usb.tier == CrashTier::Warning);
  TEST_ASSERT_TRUE(!d_usb.trigger_poweroff);

  // 3. Single app-level SIGSEGV -> SoftHang (blackbox + local backup, NO poweroff).
  eng.reset();
  CrashSignals app{};
  app.now_ms = 5000;
  app.big_app_running = true;
  app.game_render_live = true;
  app.klog.app_crash = true;
  const CrashDecision d_app = eng.evaluate(app);
  TEST_ASSERT_TRUE(d_app.tier == CrashTier::SoftHang);
  TEST_ASSERT_TRUE(d_app.write_blackbox);
  TEST_ASSERT_TRUE(d_app.trigger_local_backup);
  TEST_ASSERT_TRUE(!d_app.trigger_poweroff);

  // 4. Heavy save I/O (12s VFS) -> Healthy (no false deadlock).
  eng.reset();
  CrashSignals io{};
  io.now_ms = 15000;
  io.vfs_inflight_ms = 12000;
  TEST_ASSERT_TRUE(eng.evaluate(io).tier == CrashTier::Healthy);

  // 5. Corroborated VFS deadlock (25s + unmount storm) -> CriticalDeadlock + poweroff.
  io.now_ms = 30000;
  io.vfs_inflight_ms = 25000;
  io.klog.unmount_deadlock = true;
  const CrashDecision d_vfs = eng.evaluate(io);
  TEST_ASSERT_TRUE(d_vfs.tier == CrashTier::CriticalDeadlock);
  TEST_ASSERT_TRUE(d_vfs.trigger_poweroff);
  TEST_ASSERT_TRUE(!d_vfs.trigger_local_backup);

  // 6. Sleep / shutdown guard suppresses even fatal signals.
  eng.reset();
  CrashSignals slp{};
  slp.now_ms = 5000;
  slp.is_shutting_down = true;
  slp.klog.kernel_panic = true;
  const CrashDecision d_slp = eng.evaluate(slp);
  TEST_ASSERT_TRUE(d_slp.tier == CrashTier::Healthy);
  TEST_ASSERT_TRUE(!d_slp.trigger_poweroff);

  // 7. Kernel panic during active session -> immediate CriticalDeadlock (100% conf).
  slp.is_shutting_down = false;
  const CrashDecision d_kp = eng.evaluate(slp);
  TEST_ASSERT_TRUE(d_kp.tier == CrashTier::CriticalDeadlock);
  TEST_ASSERT_EQ_INT(100, d_kp.confidence);
  TEST_ASSERT_TRUE(d_kp.trigger_poweroff);

  // 8. Mid-game active rendering with klog gpu_hang / unmount_deadlock must NOT poweroff.
  eng.reset();
  CrashSignals live_game{};
  live_game.now_ms = 2700000; // 45 mins
  live_game.big_app_running = true;
  live_game.game_render_live = true;
  live_game.klog.gpu_hang = true;
  live_game.klog.unmount_deadlock = true;
  live_game.klog.unmount_hits = 40;
  for (int i = 0; i < 4; ++i) {
    live_game.now_ms += 1000;
    const CrashDecision d_live = eng.evaluate(live_game);
    TEST_ASSERT_TRUE(!d_live.trigger_poweroff);
  }

  // 9. 15-min idle / VLC movie playback: ShellUI HB stalls + IPC disconnects,
  //    but VFS & klog are healthy -> MUST NOT trigger poweroff.
  eng.reset();
  CrashSignals vlc{};
  vlc.now_ms = 1000;
  vlc.shellui_hb_mono_ms = 1000;
  vlc.ipc_alive = true;
  TEST_ASSERT_TRUE(eng.evaluate(vlc).tier == CrashTier::Healthy);

  vlc.now_ms = 900000; // 15 minutes
  vlc.ipc_alive = false;
  TEST_ASSERT_TRUE(!eng.evaluate(vlc).trigger_poweroff);

  vlc.now_ms = 925000; // 15m25s
  const CrashDecision d_vlc = eng.evaluate(vlc);
  TEST_ASSERT_TRUE(d_vlc.tier == CrashTier::Warning);
  TEST_ASSERT_TRUE(!d_vlc.trigger_poweroff);

  // 10. Idle/VLC + isolated GPU ring timeout log while VFS is healthy -> NO poweroff.
  vlc.now_ms = 928000;
  vlc.klog.gpu_hang = true;
  for (int i = 0; i < 4; ++i) {
    vlc.now_ms += 1000;
    TEST_ASSERT_TRUE(!eng.evaluate(vlc).trigger_poweroff);
  }

  // 11. Slow VFS probe (>= 45s) alone without UI/game/unmount corroboration
  //     must NEVER trigger CriticalDeadlock or poweroff.
  eng.reset();
  CrashSignals slow_vfs{};
  slow_vfs.now_ms = 60000;
  slow_vfs.vfs_inflight_ms = 60000;
  slow_vfs.big_app_running = true;
  slow_vfs.game_render_live = true;
  const CrashDecision d_sv = eng.evaluate(slow_vfs);
  TEST_ASSERT_TRUE(d_sv.tier != CrashTier::CriticalDeadlock);
  TEST_ASSERT_TRUE(!d_sv.trigger_poweroff);

  // 12. 25s VFS + cutscene pause (gm_stall >= 20s) without kernel/unmount fault
  //     must NOT poweroff.
  eng.reset();
  CrashSignals cut_io{};
  cut_io.now_ms = 1000;
  cut_io.big_app_running = true;
  cut_io.game_render_live = true;
  TEST_ASSERT_TRUE(eng.evaluate(cut_io).tier == CrashTier::Healthy);
  cut_io.now_ms = 2000;
  cut_io.game_render_live = false;
  TEST_ASSERT_TRUE(eng.evaluate(cut_io).tier == CrashTier::Healthy);
  cut_io.now_ms = 28000;
  cut_io.vfs_inflight_ms = 25000;
  TEST_ASSERT_TRUE(!eng.evaluate(cut_io).trigger_poweroff);

  // 13. GPU hang log + 5s VFS while ShellUI is healthy (ui_stall == 0)
  //     must NOT trigger GPU hang poweroff.
  eng.reset();
  CrashSignals gpu_ok{};
  gpu_ok.now_ms = 1000;
  gpu_ok.shellui_hb_mono_ms = 1000;
  gpu_ok.vfs_inflight_ms = 6000;
  gpu_ok.klog.gpu_hang = true;
  for (int i = 0; i < 4; ++i) {
    gpu_ok.now_ms += 1000;
    gpu_ok.shellui_hb_mono_ms = gpu_ok.now_ms;
    TEST_ASSERT_TRUE(!eng.evaluate(gpu_ok).trigger_poweroff);
  }
  return 0;
}

static int test_sys_telemetry_bapm_vm_and_thermal_peaks(void) {
  const std::string chunk =
      "<118>CPU                                     HLT GC     GFX  F    U   ID       FAN BAPM\n"
      "<118>  800  800  800  800 3200 3200 3200 3200   1   gen2  900 1200 875 00840f80   0 on\n"
      "<118>VM Stats: RSS 1341.5 0.0, kernel 427.9 0.0, wire count 517.5 0.0, swap out 0.0, page table CPU 5077/8192 GPU 158/8192\n"
      "<118>Power Mode Change: Normal\n";
  // Feed in two split chunks to verify carry-over buffer handles partial lines.
  max::daemon::telemetry::ingest_klog_chunk(std::string_view(chunk).substr(0, 64));
  max::daemon::telemetry::ingest_klog_chunk(std::string_view(chunk).substr(64));

  const auto clk = max::daemon::telemetry::clocks_snapshot();
  TEST_ASSERT_TRUE(clk.valid);
  TEST_ASSERT_EQ_INT(800, clk.cpu_mhz[0]);
  TEST_ASSERT_EQ_INT(3200, clk.cpu_mhz[7]);
  TEST_ASSERT_EQ_INT(900, clk.gfx_mhz);
  TEST_ASSERT_EQ_INT(1200, clk.fclk_mhz);
  TEST_ASSERT_EQ_INT(875, clk.uclk_mhz);
  TEST_ASSERT_STREQ("gen2", clk.pcie_gen);
  TEST_ASSERT_TRUE(clk.bapm_on);

  const auto vm = max::daemon::telemetry::vm_snapshot();
  TEST_ASSERT_TRUE(vm.valid);
  TEST_ASSERT_EQ_INT(5077, vm.pt_cpu_used);
  TEST_ASSERT_EQ_INT(8192, vm.pt_cpu_total);
  TEST_ASSERT_EQ_INT(158, vm.pt_gpu_used);
  TEST_ASSERT_STREQ("Normal", vm.power_mode);

  max::daemon::telemetry::record_thermal_sample("PPSA01417", 81, 77);
  const auto pk = max::daemon::telemetry::thermal_peak_snapshot();
  TEST_ASSERT_TRUE(pk.valid);
  TEST_ASSERT_STREQ("PPSA01417", pk.tid);
  TEST_ASSERT_EQ_INT(81, pk.peak_cpu_c);
  TEST_ASSERT_EQ_INT(58, pk.suggested_threshold_c);
  TEST_ASSERT_STREQ("Performance", pk.suggestion_label);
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
  fails += max_test_run("klog_ring_analyzer.crash_engine_false_positive_vs_real_deadlock",
                        test_crash_engine_false_positive_vs_real_deadlock);
  fails += max_test_run("sys_telemetry.bapm_vm_and_thermal_peaks",
                        test_sys_telemetry_bapm_vm_and_thermal_peaks);
  return fails;
}
