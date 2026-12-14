#pragma once

#include <cstdint>
#include <sys/types.h>

namespace max::daemon::supervisor {

enum class SupervisorPhase : uint8_t {
  Monitor = 0,
  StoppingOldLoader = 1,
  WaitingLoaderReady = 2,
  StoppingOldUtil = 3,
  WaitingUtilReady = 4,
};

struct SupervisorConfig {
  int loader_failure_threshold = 2;
  int util_ipc_failure_threshold = 3;
  uint32_t poll_step_ms = 200;
  int process_exit_max_ticks = 15;   // 3000 / 200
  int loader_ready_max_ticks = 50;   // 10000 / 200
  int util_ready_max_ticks = 75;     // 15000 / 200
  uint64_t loader_busy_grace_sec = 150;
  uint32_t healthy_interval_ms = 3000;
  uint32_t retry_interval_ms = 1000;
  unsigned max_backoff_sec = 30;
};

struct ProbeSnapshot {
  bool sleeping = false;
  pid_t loader_pid = -1;
  bool loader_alive = false;
  bool loader_busy = false;
  bool loader_9020_available = false;

  pid_t util_pid = -1;
  bool util_alive = false;
  bool util_ready = false;
  bool util_ipc_alive = false;
  bool tracked_pid_alive = false;
};

struct SupervisorAction {
  uint32_t next_delay_ms = 3000;
  pid_t kill_pid = -1;
  int kill_sig = 0;
  bool clear_loader_busy = false;
  bool send_loader_9021 = false;
  bool clear_util_ready = false;
  bool spawn_util = false;
  const char *notify_key = nullptr;
};

class RuntimeSupervisorEngine {
public:
  explicit RuntimeSupervisorEngine(SupervisorConfig cfg = {});

  void reset() noexcept;

  // Returns false when loader is busy within grace period so adapter skips
  // blocking TCP :9020 probes.
  bool should_probe_9020(uint64_t now_sec, bool loader_busy) const noexcept;

  // Pure deterministic transition: (now_sec, ProbeSnapshot) -> SupervisorAction.
  SupervisorAction step(uint64_t now_sec, const ProbeSnapshot &snap);

  // Follow-up feedback when adapter executes send_loader_9021 / spawn_util / kill.
  SupervisorAction on_loader_send_result(bool sent);
  SupervisorAction on_util_spawn_result(pid_t spawned_pid);
  SupervisorAction on_kill_failed();

  SupervisorPhase phase() const noexcept { return phase_; }
  pid_t tracked_pid() const noexcept { return tracked_pid_; }
  int loader_check_failures() const noexcept { return loader_check_failures_; }
  int loader_recovery_failures() const noexcept {
    return loader_recovery_failures_;
  }
  int util_recovery_failures() const noexcept {
    return util_recovery_failures_;
  }
  int util_ipc_failures() const noexcept { return util_ipc_failures_; }
  bool loader_outage_notified() const noexcept {
    return loader_outage_notified_;
  }
  bool util_outage_notified() const noexcept { return util_outage_notified_; }

  // Exponential backoff: 5s, 10s, 20s, capped at max_backoff_sec (30s).
  uint32_t recovery_backoff_ms(int failures) const noexcept;

private:
  SupervisorAction on_loader_recovery_failed();
  SupervisorAction on_util_recovery_failed();
  SupervisorAction begin_util_restart(const ProbeSnapshot &snap,
                                      pid_t stale_pid);
  SupervisorAction request_util_spawn(const ProbeSnapshot &snap);
  SupervisorAction check_util_health(const ProbeSnapshot &snap);

  SupervisorConfig cfg_;
  SupervisorPhase phase_ = SupervisorPhase::Monitor;
  int loader_check_failures_ = 0;
  int loader_recovery_failures_ = 0;
  int util_recovery_failures_ = 0;
  int util_ipc_failures_ = 0;
  bool loader_outage_notified_ = false;
  bool util_outage_notified_ = false;
  uint64_t loader_busy_since_ = 0;
  pid_t tracked_pid_ = -1;
  int phase_ticks_ = 0;
};

} // namespace max::daemon::supervisor
