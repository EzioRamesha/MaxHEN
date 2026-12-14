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

class SupervisorHost {
public:
  virtual ~SupervisorHost() = default;

  virtual uint64_t monotonic_seconds() const = 0;
  virtual bool is_sleeping() const = 0;
  virtual bool is_proc_alive(pid_t pid) const = 0;

  virtual pid_t private_loader_pid() const = 0;
  virtual bool private_loader_busy(pid_t loader_pid) const = 0;
  virtual void clear_loader_busy_marker() = 0;
  virtual bool loader_9020_available() const = 0;
  virtual bool send_private_loader_to_9021() = 0;

  virtual pid_t owned_util_pid() const = 0;
  virtual bool util_ready_matches(pid_t pid) const = 0;
  virtual void clear_util_ready() = 0;
  virtual bool probe_util_ipc_alive() = 0;
  virtual pid_t spawn_util() = 0;

  // Returns true if signal succeeded or target already exited (ESRCH).
  virtual bool kill_process(pid_t pid, int sig) = 0;
  virtual void notify(const char *key) = 0;
};

class RuntimeSupervisorEngine {
public:
  explicit RuntimeSupervisorEngine(SupervisorHost &host,
                                   SupervisorConfig cfg = {});

  void reset() noexcept;
  // Executes one supervisor tick and returns the next timer delay in ms.
  uint32_t tick();

  SupervisorPhase phase() const noexcept { return phase_; }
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

  uint32_t recovery_backoff_ms(int failures) const noexcept;

private:
  uint32_t on_loader_recovery_failed();
  uint32_t on_util_recovery_failed();
  uint32_t begin_util_spawn();
  uint32_t check_util_health();

  SupervisorHost &host_;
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
