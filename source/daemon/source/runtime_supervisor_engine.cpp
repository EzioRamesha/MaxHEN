#include "runtime_supervisor_engine.hpp"

#include <algorithm>
#include <csignal>

namespace max::daemon::supervisor {

RuntimeSupervisorEngine::RuntimeSupervisorEngine(SupervisorHost &host,
                                                 SupervisorConfig cfg)
    : host_(host), cfg_(cfg) {}

void RuntimeSupervisorEngine::reset() noexcept {
  phase_ = SupervisorPhase::Monitor;
  loader_check_failures_ = 0;
  loader_recovery_failures_ = 0;
  util_recovery_failures_ = 0;
  util_ipc_failures_ = 0;
  loader_outage_notified_ = false;
  util_outage_notified_ = false;
  loader_busy_since_ = 0;
  tracked_pid_ = -1;
  phase_ticks_ = 0;
}

uint32_t RuntimeSupervisorEngine::recovery_backoff_ms(
    int failures) const noexcept {
  const unsigned seconds =
      std::min(static_cast<unsigned>(std::max(failures, 1) * 5),
               cfg_.max_backoff_sec);
  return seconds * 1000u;
}

uint32_t RuntimeSupervisorEngine::on_loader_recovery_failed() {
  phase_ = SupervisorPhase::Monitor;
  tracked_pid_ = -1;
  phase_ticks_ = 0;
  ++loader_recovery_failures_;
  if (loader_recovery_failures_ == 3)
    host_.notify("notify.loader.recover_failed");
  return recovery_backoff_ms(loader_recovery_failures_);
}

uint32_t RuntimeSupervisorEngine::on_util_recovery_failed() {
  phase_ = SupervisorPhase::Monitor;
  tracked_pid_ = -1;
  phase_ticks_ = 0;
  ++util_recovery_failures_;
  if (util_recovery_failures_ == 3)
    host_.notify("notify.util.restart_failed");
  return recovery_backoff_ms(util_recovery_failures_);
}

uint32_t RuntimeSupervisorEngine::begin_util_spawn() {
  if (!host_.loader_9020_available())
    return on_util_recovery_failed();
  host_.clear_util_ready();
  const pid_t spawned_pid = host_.spawn_util();
  if (spawned_pid <= 1)
    return on_util_recovery_failed();
  phase_ = SupervisorPhase::WaitingUtilReady;
  tracked_pid_ = spawned_pid;
  phase_ticks_ = 0;
  return cfg_.poll_step_ms;
}

uint32_t RuntimeSupervisorEngine::check_util_health() {
  const pid_t util_pid = host_.owned_util_pid();
  const bool util_healthy = util_pid > 1;
  if (util_healthy && !host_.is_sleeping()) {
    if (host_.probe_util_ipc_alive()) {
      util_ipc_failures_ = 0;
    } else {
      ++util_ipc_failures_;
      if (util_ipc_failures_ == 1 && util_pid > 1)
        (void)host_.kill_process(util_pid, SIGUSR1);
      if (util_ipc_failures_ >= cfg_.util_ipc_failure_threshold) {
        if (util_pid > 1)
          (void)host_.kill_process(util_pid, SIGKILL);
        util_ipc_failures_ = 0;
        if (!util_outage_notified_) {
          host_.notify("notify.util.restarting");
          util_outage_notified_ = true;
        }
        if (util_pid > 1 && host_.is_proc_alive(util_pid)) {
          phase_ = SupervisorPhase::StoppingOldUtil;
          tracked_pid_ = util_pid;
          phase_ticks_ = 0;
          return cfg_.poll_step_ms;
        }
        if (host_.util_ready_matches(util_pid))
          host_.clear_util_ready();
        return begin_util_spawn();
      }
    }
  }

  if (!util_healthy) {
    if (!util_outage_notified_) {
      host_.notify("notify.util.restarting");
      util_outage_notified_ = true;
    }
    if (util_pid > 1) {
      (void)host_.kill_process(util_pid, SIGKILL);
      if (host_.is_proc_alive(util_pid)) {
        phase_ = SupervisorPhase::StoppingOldUtil;
        tracked_pid_ = util_pid;
        phase_ticks_ = 0;
        return cfg_.poll_step_ms;
      }
      if (host_.util_ready_matches(util_pid))
        host_.clear_util_ready();
    }
    return begin_util_spawn();
  }

  util_recovery_failures_ = 0;
  util_outage_notified_ = false;
  return cfg_.healthy_interval_ms;
}

uint32_t RuntimeSupervisorEngine::tick() {
  switch (phase_) {
  case SupervisorPhase::StoppingOldLoader: {
    if (tracked_pid_ > 1 && host_.is_proc_alive(tracked_pid_)) {
      if (++phase_ticks_ < cfg_.process_exit_max_ticks)
        return cfg_.poll_step_ms;
      return on_loader_recovery_failed();
    }
    if (!host_.send_private_loader_to_9021())
      return on_loader_recovery_failed();
    phase_ = SupervisorPhase::WaitingLoaderReady;
    tracked_pid_ = -1;
    phase_ticks_ = 0;
    return cfg_.poll_step_ms;
  }

  case SupervisorPhase::WaitingLoaderReady: {
    if (host_.loader_9020_available()) {
      const pid_t pid = host_.private_loader_pid();
      if (pid > 1) {
        host_.notify("notify.loader.recovered");
        phase_ = SupervisorPhase::Monitor;
        loader_check_failures_ = 0;
        loader_recovery_failures_ = 0;
        loader_outage_notified_ = false;
        loader_busy_since_ = 0;
        return check_util_health();
      }
    }
    if (++phase_ticks_ < cfg_.loader_ready_max_ticks)
      return cfg_.poll_step_ms;
    return on_loader_recovery_failed();
  }

  case SupervisorPhase::StoppingOldUtil: {
    if (tracked_pid_ > 1 && host_.is_proc_alive(tracked_pid_) &&
        ++phase_ticks_ < cfg_.process_exit_max_ticks) {
      return cfg_.poll_step_ms;
    }
    if (tracked_pid_ > 1 && host_.util_ready_matches(tracked_pid_))
      host_.clear_util_ready();
    return begin_util_spawn();
  }

  case SupervisorPhase::WaitingUtilReady: {
    const pid_t spawned_pid = tracked_pid_;
    if (spawned_pid <= 1 || !host_.is_proc_alive(spawned_pid))
      return on_util_recovery_failed();
    if (host_.util_ready_matches(spawned_pid)) {
      host_.notify("notify.util.restarted");
      phase_ = SupervisorPhase::Monitor;
      tracked_pid_ = -1;
      phase_ticks_ = 0;
      util_recovery_failures_ = 0;
      util_ipc_failures_ = 0;
      util_outage_notified_ = false;
      return cfg_.healthy_interval_ms;
    }
    if (++phase_ticks_ < cfg_.util_ready_max_ticks)
      return cfg_.poll_step_ms;
    (void)host_.kill_process(spawned_pid, SIGKILL);
    if (host_.util_ready_matches(spawned_pid))
      host_.clear_util_ready();
    return on_util_recovery_failed();
  }

  case SupervisorPhase::Monitor: {
    const pid_t pid = host_.private_loader_pid();
    const bool busy = host_.private_loader_busy(pid);
    bool busy_timed_out = false;
    if (busy) {
      const uint64_t now = host_.monotonic_seconds();
      if (loader_busy_since_ == 0)
        loader_busy_since_ = now;
      busy_timed_out =
          now != 0 && loader_busy_since_ != 0 &&
          now - loader_busy_since_ >= cfg_.loader_busy_grace_sec;
    } else {
      loader_busy_since_ = 0;
    }

    if (busy && !busy_timed_out) {
      loader_check_failures_ = 0;
      return cfg_.retry_interval_ms;
    }

    if (!host_.loader_9020_available()) {
      if (++loader_check_failures_ < cfg_.loader_failure_threshold)
        return cfg_.retry_interval_ms;

      if (!loader_outage_notified_) {
        host_.notify("notify.loader.recovering");
        loader_outage_notified_ = true;
      }

      if (pid > 1) {
        if (host_.private_loader_busy(pid) && !busy_timed_out) {
          loader_check_failures_ = 0;
          return cfg_.retry_interval_ms;
        }
        if (!host_.kill_process(pid, SIGKILL))
          return on_loader_recovery_failed();
        if (host_.is_proc_alive(pid)) {
          phase_ = SupervisorPhase::StoppingOldLoader;
          tracked_pid_ = pid;
          phase_ticks_ = 0;
          return cfg_.poll_step_ms;
        }
      }

      if (!host_.send_private_loader_to_9021())
        return on_loader_recovery_failed();
      phase_ = SupervisorPhase::WaitingLoaderReady;
      tracked_pid_ = -1;
      phase_ticks_ = 0;
      return cfg_.poll_step_ms;
    }

    if (busy_timed_out)
      host_.clear_loader_busy_marker();
    loader_check_failures_ = 0;
    loader_recovery_failures_ = 0;
    loader_outage_notified_ = false;
    loader_busy_since_ = 0;
    return check_util_health();
  }
  }
  return cfg_.healthy_interval_ms;
}

} // namespace max::daemon::supervisor
