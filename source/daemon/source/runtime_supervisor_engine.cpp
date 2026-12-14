#include "runtime_supervisor_engine.hpp"

#include <algorithm>
#include <csignal>

namespace max::daemon::supervisor {

RuntimeSupervisorEngine::RuntimeSupervisorEngine(SupervisorConfig cfg)
    : cfg_(cfg) {}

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
  const unsigned shift =
      static_cast<unsigned>(std::min(std::max(failures, 1) - 1, 4));
  const unsigned seconds = std::min(5u << shift, cfg_.max_backoff_sec);
  return seconds * 1000u;
}

bool RuntimeSupervisorEngine::should_probe_9020(uint64_t now_sec,
                                                bool loader_busy) const
    noexcept {
  if (phase_ != SupervisorPhase::Monitor)
    return true;
  if (!loader_busy)
    return true;
  if (loader_busy_since_ == 0 || now_sec == 0)
    return false;
  return (now_sec - loader_busy_since_) >= cfg_.loader_busy_grace_sec;
}

SupervisorAction RuntimeSupervisorEngine::on_loader_recovery_failed() {
  SupervisorAction act{};
  phase_ = SupervisorPhase::Monitor;
  tracked_pid_ = -1;
  phase_ticks_ = 0;
  ++loader_recovery_failures_;
  if (loader_recovery_failures_ == 3)
    act.notify_key = "notify.loader.recover_failed";
  act.next_delay_ms = recovery_backoff_ms(loader_recovery_failures_);
  return act;
}

SupervisorAction RuntimeSupervisorEngine::on_util_recovery_failed() {
  SupervisorAction act{};
  phase_ = SupervisorPhase::Monitor;
  tracked_pid_ = -1;
  phase_ticks_ = 0;
  ++util_recovery_failures_;
  if (util_recovery_failures_ == 3)
    act.notify_key = "notify.util.restart_failed";
  act.next_delay_ms = recovery_backoff_ms(util_recovery_failures_);
  return act;
}

SupervisorAction RuntimeSupervisorEngine::on_loader_send_result(bool sent) {
  if (!sent)
    return on_loader_recovery_failed();
  phase_ = SupervisorPhase::WaitingLoaderReady;
  tracked_pid_ = -1;
  phase_ticks_ = 0;
  SupervisorAction act{};
  act.next_delay_ms = cfg_.poll_step_ms;
  return act;
}

SupervisorAction RuntimeSupervisorEngine::on_util_spawn_result(
    pid_t spawned_pid) {
  if (spawned_pid <= 1)
    return on_util_recovery_failed();
  phase_ = SupervisorPhase::WaitingUtilReady;
  tracked_pid_ = spawned_pid;
  phase_ticks_ = 0;
  SupervisorAction act{};
  act.next_delay_ms = cfg_.poll_step_ms;
  return act;
}

SupervisorAction RuntimeSupervisorEngine::on_kill_failed() {
  return on_loader_recovery_failed();
}

SupervisorAction RuntimeSupervisorEngine::request_util_spawn(
    const ProbeSnapshot &snap) {
  if (!snap.loader_9020_available)
    return on_util_recovery_failed();
  SupervisorAction act{};
  act.clear_util_ready = true;
  act.spawn_util = true;
  act.next_delay_ms = cfg_.poll_step_ms;
  return act;
}

SupervisorAction RuntimeSupervisorEngine::begin_util_restart(
    const ProbeSnapshot &snap, pid_t stale_pid) {
  SupervisorAction act{};
  if (!util_outage_notified_) {
    act.notify_key = "notify.util.restarting";
    util_outage_notified_ = true;
  }
  if (stale_pid > 1) {
    act.kill_pid = stale_pid;
    act.kill_sig = SIGKILL;
    if (snap.util_alive) {
      phase_ = SupervisorPhase::StoppingOldUtil;
      tracked_pid_ = stale_pid;
      phase_ticks_ = 0;
      act.next_delay_ms = cfg_.poll_step_ms;
      return act;
    }
  }
  SupervisorAction spawn = request_util_spawn(snap);
  spawn.kill_pid = act.kill_pid;
  spawn.kill_sig = act.kill_sig;
  if (!spawn.notify_key)
    spawn.notify_key = act.notify_key;
  return spawn;
}

SupervisorAction RuntimeSupervisorEngine::check_util_health(
    const ProbeSnapshot &snap) {
  const bool util_healthy = snap.util_pid > 1;
  if (util_healthy && !snap.sleeping) {
    if (snap.util_ipc_alive) {
      util_ipc_failures_ = 0;
    } else {
      ++util_ipc_failures_;
      if (util_ipc_failures_ >= cfg_.util_ipc_failure_threshold) {
        util_ipc_failures_ = 0;
        return begin_util_restart(snap, snap.util_pid);
      }
      SupervisorAction act{};
      if (util_ipc_failures_ == 1) {
        act.kill_pid = snap.util_pid;
        act.kill_sig = SIGUSR1;
      }
      act.next_delay_ms = cfg_.healthy_interval_ms;
      return act;
    }
  }

  if (!util_healthy)
    return begin_util_restart(snap, snap.util_pid);

  util_recovery_failures_ = 0;
  util_outage_notified_ = false;
  SupervisorAction act{};
  act.next_delay_ms = cfg_.healthy_interval_ms;
  return act;
}

SupervisorAction RuntimeSupervisorEngine::step(uint64_t now_sec,
                                               const ProbeSnapshot &snap) {
  switch (phase_) {
  case SupervisorPhase::StoppingOldLoader: {
    if (tracked_pid_ > 1 && snap.tracked_pid_alive) {
      if (++phase_ticks_ < cfg_.process_exit_max_ticks) {
        SupervisorAction act{};
        act.next_delay_ms = cfg_.poll_step_ms;
        return act;
      }
      return on_loader_recovery_failed();
    }
    SupervisorAction act{};
    act.send_loader_9021 = true;
    act.next_delay_ms = cfg_.poll_step_ms;
    return act;
  }

  case SupervisorPhase::WaitingLoaderReady: {
    if (snap.loader_9020_available && snap.loader_pid > 1) {
      phase_ = SupervisorPhase::Monitor;
      loader_check_failures_ = 0;
      loader_recovery_failures_ = 0;
      loader_outage_notified_ = false;
      loader_busy_since_ = 0;
      SupervisorAction act = check_util_health(snap);
      if (!act.notify_key)
        act.notify_key = "notify.loader.recovered";
      return act;
    }
    if (++phase_ticks_ < cfg_.loader_ready_max_ticks) {
      SupervisorAction act{};
      act.next_delay_ms = cfg_.poll_step_ms;
      return act;
    }
    return on_loader_recovery_failed();
  }

  case SupervisorPhase::StoppingOldUtil: {
    if (tracked_pid_ > 1 && snap.tracked_pid_alive &&
        ++phase_ticks_ < cfg_.process_exit_max_ticks) {
      SupervisorAction act{};
      act.next_delay_ms = cfg_.poll_step_ms;
      return act;
    }
    return request_util_spawn(snap);
  }

  case SupervisorPhase::WaitingUtilReady: {
    const pid_t spawned_pid = tracked_pid_;
    if (spawned_pid <= 1 || !snap.tracked_pid_alive)
      return on_util_recovery_failed();
    if (snap.util_ready) {
      phase_ = SupervisorPhase::Monitor;
      tracked_pid_ = -1;
      phase_ticks_ = 0;
      util_recovery_failures_ = 0;
      util_ipc_failures_ = 0;
      util_outage_notified_ = false;
      SupervisorAction act{};
      act.notify_key = "notify.util.restarted";
      act.next_delay_ms = cfg_.healthy_interval_ms;
      return act;
    }
    if (++phase_ticks_ < cfg_.util_ready_max_ticks) {
      SupervisorAction act{};
      act.next_delay_ms = cfg_.poll_step_ms;
      return act;
    }
    SupervisorAction fail = on_util_recovery_failed();
    fail.kill_pid = spawned_pid;
    fail.kill_sig = SIGKILL;
    fail.clear_util_ready = true;
    return fail;
  }

  case SupervisorPhase::Monitor: {
    bool busy_timed_out = false;
    if (snap.loader_busy) {
      if (loader_busy_since_ == 0)
        loader_busy_since_ = now_sec;
      busy_timed_out =
          now_sec != 0 && loader_busy_since_ != 0 &&
          (now_sec - loader_busy_since_) >= cfg_.loader_busy_grace_sec;
    } else {
      loader_busy_since_ = 0;
    }

    if (snap.loader_busy && !busy_timed_out) {
      loader_check_failures_ = 0;
      SupervisorAction act{};
      act.next_delay_ms = cfg_.retry_interval_ms;
      return act;
    }

    if (!snap.loader_9020_available) {
      if (++loader_check_failures_ < cfg_.loader_failure_threshold) {
        SupervisorAction act{};
        act.next_delay_ms = cfg_.retry_interval_ms;
        return act;
      }

      SupervisorAction act{};
      if (!loader_outage_notified_) {
        act.notify_key = "notify.loader.recovering";
        loader_outage_notified_ = true;
      }

      if (snap.loader_pid > 1) {
        act.kill_pid = snap.loader_pid;
        act.kill_sig = SIGKILL;
        if (snap.loader_alive) {
          phase_ = SupervisorPhase::StoppingOldLoader;
          tracked_pid_ = snap.loader_pid;
          phase_ticks_ = 0;
          act.next_delay_ms = cfg_.poll_step_ms;
          return act;
        }
      }

      act.send_loader_9021 = true;
      act.next_delay_ms = cfg_.poll_step_ms;
      return act;
    }

    loader_check_failures_ = 0;
    loader_recovery_failures_ = 0;
    loader_outage_notified_ = false;
    loader_busy_since_ = 0;
    SupervisorAction act = check_util_health(snap);
    if (busy_timed_out)
      act.clear_loader_busy = true;
    return act;
  }
  }

  SupervisorAction fallback{};
  fallback.next_delay_ms = cfg_.healthy_interval_ms;
  return fallback;
}

} // namespace max::daemon::supervisor
