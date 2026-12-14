#include "runtime_supervisor_engine.hpp"
#include "test_harness.h"

#include <csignal>

namespace {

using namespace max::daemon::supervisor;

static int test_lazy_busy_skip_and_loader_recovery(void) {
  RuntimeSupervisorEngine eng;

  ProbeSnapshot healthy{};
  healthy.loader_pid = 10;
  healthy.loader_alive = true;
  healthy.loader_9020_available = true;
  healthy.util_pid = 20;
  healthy.util_alive = true;
  healthy.util_ipc_alive = true;

  SupervisorAction act = eng.step(100, healthy);
  TEST_ASSERT_EQ_U64(3000u, act.next_delay_ms);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::Monitor);

  // Busy loader must skip :9020 TCP probe within grace period.
  ProbeSnapshot busy = healthy;
  busy.loader_busy = true;
  busy.loader_9020_available = false;
  TEST_ASSERT_TRUE(!eng.should_probe_9020(100, true));
  act = eng.step(100, busy);
  TEST_ASSERT_EQ_U64(1000u, act.next_delay_ms);
  TEST_ASSERT_TRUE(!eng.should_probe_9020(200, true));

  // Past grace period (150s), probe fires and after 2 failures recovers.
  TEST_ASSERT_TRUE(eng.should_probe_9020(251, true));
  act = eng.step(251, busy); // failure 1/2
  TEST_ASSERT_EQ_U64(1000u, act.next_delay_ms);
  act = eng.step(252, busy); // failure 2/2 -> StoppingOldLoader
  TEST_ASSERT_EQ_U64(200u, act.next_delay_ms);
  TEST_ASSERT_EQ_INT(SIGKILL, act.kill_sig);
  TEST_ASSERT_STREQ("notify.loader.recovering", act.notify_key);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::StoppingOldLoader);
  TEST_ASSERT_TRUE(eng.loader_outage_notified());

  // Old loader exits -> send_loader_9021 -> on_loader_send_result(true)
  ProbeSnapshot exiting = busy;
  exiting.tracked_pid_alive = false;
  act = eng.step(253, exiting);
  TEST_ASSERT_TRUE(act.send_loader_9021);
  act = eng.on_loader_send_result(true);
  TEST_ASSERT_EQ_U64(200u, act.next_delay_ms);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::WaitingLoaderReady);

  // Loader comes back ready -> Monitor
  ProbeSnapshot back = healthy;
  back.loader_pid = 11;
  act = eng.step(254, back);
  TEST_ASSERT_EQ_U64(3000u, act.next_delay_ms);
  TEST_ASSERT_STREQ("notify.loader.recovered", act.notify_key);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::Monitor);
  TEST_ASSERT_TRUE(!eng.loader_outage_notified());
  return 0;
}

static int test_util_ipc_failure_and_exponential_backoff(void) {
  RuntimeSupervisorEngine eng;

  ProbeSnapshot bad_ipc{};
  bad_ipc.loader_pid = 10;
  bad_ipc.loader_alive = true;
  bad_ipc.loader_9020_available = true;
  bad_ipc.util_pid = 20;
  bad_ipc.util_alive = true;
  bad_ipc.util_ipc_alive = false;

  SupervisorAction act = eng.step(10, bad_ipc); // IPC fail 1 -> SIGUSR1
  TEST_ASSERT_EQ_INT(SIGUSR1, act.kill_sig);
  TEST_ASSERT_EQ_U64(3000u, act.next_delay_ms);

  act = eng.step(13, bad_ipc); // IPC fail 2
  TEST_ASSERT_EQ_INT(0, act.kill_sig);

  act = eng.step(16, bad_ipc); // IPC fail 3 -> SIGKILL + StoppingOldUtil
  TEST_ASSERT_EQ_INT(SIGKILL, act.kill_sig);
  TEST_ASSERT_STREQ("notify.util.restarting", act.notify_key);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::StoppingOldUtil);

  // Old util exits -> spawn_util -> WaitingUtilReady -> ready -> Monitor
  ProbeSnapshot util_gone = bad_ipc;
  util_gone.tracked_pid_alive = false;
  act = eng.step(17, util_gone);
  TEST_ASSERT_TRUE(act.spawn_util);
  TEST_ASSERT_TRUE(act.clear_util_ready);

  act = eng.on_util_spawn_result(21);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::WaitingUtilReady);

  ProbeSnapshot util_ready = bad_ipc;
  util_ready.tracked_pid_alive = true;
  util_ready.util_ready = true;
  act = eng.step(18, util_ready);
  TEST_ASSERT_STREQ("notify.util.restarted", act.notify_key);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::Monitor);

  // Exponential backoff: 5s, 10s, 20s, capped at 30s
  TEST_ASSERT_EQ_U64(5000u, eng.recovery_backoff_ms(1));
  TEST_ASSERT_EQ_U64(10000u, eng.recovery_backoff_ms(2));
  TEST_ASSERT_EQ_U64(20000u, eng.recovery_backoff_ms(3));
  TEST_ASSERT_EQ_U64(30000u, eng.recovery_backoff_ms(4));
  TEST_ASSERT_EQ_U64(30000u, eng.recovery_backoff_ms(10));
  return 0;
}

} // namespace

extern "C" int test_runtime_supervisor_suite(void) {
  int failures = 0;
  failures += max_test_run("lazy_busy_skip_and_loader_recovery",
                           test_lazy_busy_skip_and_loader_recovery);
  failures += max_test_run("util_ipc_failure_and_exponential_backoff",
                           test_util_ipc_failure_and_exponential_backoff);
  return failures;
}
