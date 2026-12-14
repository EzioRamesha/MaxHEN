#include "runtime_supervisor_engine.hpp"
#include "test_harness.h"

#include <csignal>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace max::daemon::supervisor;

class FakeSupervisorHost final : public SupervisorHost {
public:
  uint64_t now_sec = 100;
  bool sleeping = false;
  pid_t loader_pid = 10;
  bool loader_alive = true;
  bool loader_busy = false;
  bool loader_9020_ok = true;
  bool send_9021_ok = true;
  int loader_9020_probes = 0;
  int clear_busy_calls = 0;
  int send_9021_calls = 0;

  pid_t util_pid = 20;
  bool util_alive = true;
  bool util_ready = true;
  bool util_ipc_ok = true;
  pid_t next_spawn_util_pid = 21;
  int spawn_util_calls = 0;
  int clear_util_ready_calls = 0;

  std::vector<std::pair<pid_t, int>> kills;
  std::vector<std::string> notifications;

  uint64_t monotonic_seconds() const override { return now_sec; }
  bool is_sleeping() const override { return sleeping; }
  bool is_proc_alive(pid_t pid) const override {
    if (pid == loader_pid)
      return loader_alive;
    if (pid == util_pid)
      return util_alive;
    return false;
  }

  pid_t private_loader_pid() const override { return loader_pid; }
  bool private_loader_busy(pid_t) const override { return loader_busy; }
  void clear_loader_busy_marker() override {
    ++clear_busy_calls;
    loader_busy = false;
  }
  bool loader_9020_available() const override {
    ++const_cast<FakeSupervisorHost *>(this)->loader_9020_probes;
    return loader_9020_ok;
  }
  bool send_private_loader_to_9021() override {
    ++send_9021_calls;
    return send_9021_ok;
  }

  pid_t owned_util_pid() const override { return util_pid; }
  bool util_ready_matches(pid_t pid) const override {
    return util_ready && pid == util_pid;
  }
  void clear_util_ready() override {
    ++clear_util_ready_calls;
    util_ready = false;
  }
  bool probe_util_ipc_alive() override { return util_ipc_ok; }
  pid_t spawn_util() override {
    ++spawn_util_calls;
    if (next_spawn_util_pid > 1) {
      util_pid = next_spawn_util_pid;
      util_alive = true;
    }
    return next_spawn_util_pid;
  }

  bool kill_process(pid_t pid, int sig) override {
    kills.emplace_back(pid, sig);
    return true;
  }
  void notify(const char *key) override { notifications.emplace_back(key); }
};

static int test_lazy_busy_skip_and_loader_recovery(void) {
  FakeSupervisorHost host;
  RuntimeSupervisorEngine eng(host);

  // Healthy tick
  TEST_ASSERT_EQ_U64(3000u, eng.tick());
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::Monitor);

  // Busy loader must skip :9020 TCP probe within grace period.
  host.loader_busy = true;
  host.loader_9020_ok = false;
  const int probes_before = host.loader_9020_probes;
  TEST_ASSERT_EQ_U64(1000u, eng.tick());
  TEST_ASSERT_EQ_INT(probes_before, host.loader_9020_probes);

  // Past grace period (150s), loader probe fires and after 2 failures recovers.
  host.now_sec += 151;
  TEST_ASSERT_EQ_U64(1000u, eng.tick()); // failure 1/2
  TEST_ASSERT_EQ_U64(200u, eng.tick());  // failure 2/2 -> StoppingOldLoader
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::StoppingOldLoader);
  TEST_ASSERT_TRUE(eng.loader_outage_notified());

  // Old loader exits -> sends to :9021 -> WaitingLoaderReady
  host.loader_alive = false;
  TEST_ASSERT_EQ_U64(200u, eng.tick());
  TEST_ASSERT_EQ_INT(1, host.send_9021_calls);
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::WaitingLoaderReady);

  // Loader comes back ready -> Monitor
  host.loader_9020_ok = true;
  host.loader_pid = 11;
  host.loader_alive = true;
  TEST_ASSERT_EQ_U64(3000u, eng.tick());
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::Monitor);
  TEST_ASSERT_TRUE(!eng.loader_outage_notified());
  return 0;
}

static int test_util_ipc_failure_and_backoff_cap(void) {
  FakeSupervisorHost host;
  RuntimeSupervisorEngine eng(host);

  host.util_ipc_ok = false;
  TEST_ASSERT_EQ_U64(3000u, eng.tick()); // IPC fail 1 -> SIGUSR1
  TEST_ASSERT_EQ_U64(1u, host.kills.size());
  TEST_ASSERT_EQ_INT(SIGUSR1, host.kills[0].second);

  TEST_ASSERT_EQ_U64(3000u, eng.tick()); // IPC fail 2
  TEST_ASSERT_EQ_U64(200u, eng.tick());  // IPC fail 3 -> SIGKILL + StoppingOldUtil
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::StoppingOldUtil);
  TEST_ASSERT_EQ_INT(SIGKILL, host.kills.back().second);

  // Old util exits -> spawn new util -> WaitingUtilReady -> ready -> Monitor
  host.util_alive = false;
  host.util_ready = false;
  TEST_ASSERT_EQ_U64(200u, eng.tick());
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::WaitingUtilReady);
  TEST_ASSERT_EQ_INT(1, host.spawn_util_calls);

  host.util_ready = true;
  TEST_ASSERT_EQ_U64(3000u, eng.tick());
  TEST_ASSERT_TRUE(eng.phase() == SupervisorPhase::Monitor);

  // Backoff escalation and 30s cap
  TEST_ASSERT_EQ_U64(5000u, eng.recovery_backoff_ms(1));
  TEST_ASSERT_EQ_U64(15000u, eng.recovery_backoff_ms(3));
  TEST_ASSERT_EQ_U64(30000u, eng.recovery_backoff_ms(10));
  return 0;
}

} // namespace

extern "C" int test_runtime_supervisor_suite(void) {
  int failures = 0;
  failures += max_test_run("lazy_busy_skip_and_loader_recovery", test_lazy_busy_skip_and_loader_recovery);
  failures += max_test_run("util_ipc_failure_and_backoff_cap", test_util_ipc_failure_and_backoff_cap);
  return failures;
}
