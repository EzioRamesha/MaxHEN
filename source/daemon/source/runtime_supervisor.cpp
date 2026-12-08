/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Non-blocking kqueue EVFILT_TIMER runtime dependency supervisor:
 *   external :9021 (bootstrap/recovery) -> private :9020 -> util
 *
 * Uses a persistent IPC_Client probe (zero per-probe socket/thread churn) and
 * interruptible EVFILT_TIMER state transitions with zero sleep()/usleep().
 */

#include "daemon_housekeeping.hpp"
#include "daemon_ops.hpp"
#include "daemon_power_state.hpp"

#include <elfldr_remote.h>
#include <msg.hpp>
#include <max/elfldr.h>
#include <max/ipc_client.hpp>
#include <max/log.h>
#include <max/notify.h>
#include <max/proc_query.h>
#include <max/ready.h>
#include <max/runtime_bins.h>
#include <max/system_tmp.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

extern "C" {
int sceKernelGetProcessName(int pid, char *name);
}

namespace {

constexpr int kLoaderFailureThreshold = 2;
constexpr int kUtilIpcFailureThreshold = 3;
constexpr uint32_t kPollStepMs = 200;
constexpr int kProcessExitMaxTicks = 3000 / kPollStepMs;
constexpr int kLoaderReadyMaxTicks = 10000 / kPollStepMs;
constexpr int kUtilReadyMaxTicks = 15000 / kPollStepMs;
constexpr int kUtilIpcProbeTimeoutMs = 2000;
constexpr uint64_t kLoaderBusyGraceSeconds = 150;
constexpr uint32_t kHealthyIntervalMs = 3000;
constexpr uint32_t kRetryIntervalMs = 1000;
constexpr unsigned kMaxBackoffSeconds = 30;

pid_t read_pid_marker(const char *path) {
  if (!path)
    return -1;
  const int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;

  char buf[32] = {};
  const ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0)
    return -1;

  char *end = nullptr;
  errno = 0;
  const long value = strtol(buf, &end, 10);
  if (errno != 0 || end == buf || value <= 1 || value > INT_MAX ||
      *end != '\0')
    return -1;
  return static_cast<pid_t>(value);
}

uint64_t monotonic_seconds() {
  struct timespec ts = {};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return static_cast<uint64_t>(ts.tv_sec);
}

bool process_has_name(pid_t pid, const char *expected) {
  if (pid <= 1 || !expected || !max_proc_is_alive(pid))
    return false;
  char name[32] = {};
  return sceKernelGetProcessName(pid, name) == 0 &&
         strcmp(name, expected) == 0;
}

pid_t owned_ready_process_pid(const char *ready_name,
                              const char *expected_process_name) {
  pid_t pid = -1;
  if (max_ready_read_pid(ready_name, &pid) &&
      process_has_name(pid, expected_process_name))
    return pid;
  max_ready_clear(ready_name);
  return -1;
}

pid_t private_loader_pid() {
  const pid_t recorded = read_pid_marker(MAX_SYSTEM_TMP_ELFLDR_STATE);
  if (process_has_name(recorded, "max_elfldr.elf"))
    return recorded;

  if (recorded > 1)
    unlink(MAX_SYSTEM_TMP_ELFLDR_STATE);
  return -1;
}

bool private_loader_busy(pid_t loader_pid) {
  const pid_t busy_pid = read_pid_marker(MAX_SYSTEM_TMP_ELFLDR_BUSY);
  if (busy_pid <= 1)
    return false;
  if (!process_has_name(busy_pid, "max_elfldr.elf")) {
    unlink(MAX_SYSTEM_TMP_ELFLDR_BUSY);
    return false;
  }
  return loader_pid <= 1 || busy_pid == loader_pid;
}

bool util_running() {
  return owned_ready_process_pid(MAX_READY_UTIL, "max_util.elf") > 1;
}

bool probe_util_ipc_alive() {
  static IPC_Client probe(UTIL_IPC_SOC, /*util_daemon=*/true,
                          kUtilIpcProbeTimeoutMs);
  std::string out;
  return probe.ipc_send_command(BREW_UTIL_TEST_CONNECTION, out, "",
                                kUtilIpcProbeTimeoutMs);
}

uint32_t recovery_backoff_ms(int failures) {
  const unsigned seconds =
      std::min(static_cast<unsigned>(std::max(failures, 1) * 5),
               kMaxBackoffSeconds);
  return seconds * 1000u;
}

bool send_private_loader_to_9021() {
  unlink(MAX_SYSTEM_TMP_ELFLDR_STATE);
  unlink(MAX_SYSTEM_TMP_ELFLDR_BUSY);

  if (!elfldr_remote_available()) {
    LOG_WARN("runtime supervisor: external recovery elfldr :9021 unavailable");
    return false;
  }

  uint8_t *loader_elf = nullptr;
  size_t loader_size = 0;
  if (!max_runtime_bin_load(MAX_RUNTIME_BIN_ELFLDR, &loader_elf,
                              &loader_size) ||
      elfldr_sanity_check(loader_elf, loader_size) != 0) {
    std::free(loader_elf);
    LOG_ERROR("runtime supervisor: verified %s unavailable for :9021 recovery",
              MAX_RUNTIME_BIN_ELFLDR);
    return false;
  }

  LOG_INFO("runtime supervisor: launching verified private elfldr (%zu B) via :9021",
           loader_size);
  const bool sent =
      elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, loader_elf, loader_size);
  std::free(loader_elf);
  if (!sent) {
    LOG_ERROR("runtime supervisor: failed to send private elfldr to :9021");
  }
  return sent;
}

enum class SupervisorPhase : uint8_t {
  Monitor = 0,
  StoppingOldLoader = 1,
  WaitingLoaderReady = 2,
  StoppingOldUtil = 3,
  WaitingUtilReady = 4,
};

struct SupervisorState {
  max::lifecycle::KqueueReactor *reactor = nullptr;
  SupervisorPhase phase = SupervisorPhase::Monitor;
  int loader_check_failures = 0;
  int loader_recovery_failures = 0;
  int util_recovery_failures = 0;
  int util_ipc_failures = 0;
  bool loader_outage_notified = false;
  bool util_outage_notified = false;
  uint64_t loader_busy_since = 0;
  pid_t tracked_pid = -1;
  int phase_ticks = 0;

  void reset() noexcept {
    phase = SupervisorPhase::Monitor;
    loader_check_failures = 0;
    loader_recovery_failures = 0;
    util_recovery_failures = 0;
    util_ipc_failures = 0;
    loader_outage_notified = false;
    util_outage_notified = false;
    loader_busy_since = 0;
    tracked_pid = -1;
    phase_ticks = 0;
  }
};

SupervisorState g_sup;

void on_supervisor_timer(uintptr_t, void *opaque);

void schedule_next(SupervisorState *self, uint32_t delay_ms) {
  if (!self || !self->reactor ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }
  (void)self->reactor->set_oneshot_timer(
      max::daemon::housekeeping::kTimerRuntimeSupervisor, delay_ms,
      on_supervisor_timer, self);
}

void on_loader_recovery_failed(SupervisorState *self) {
  self->phase = SupervisorPhase::Monitor;
  self->tracked_pid = -1;
  self->phase_ticks = 0;
  ++self->loader_recovery_failures;
  LOG_ERROR("runtime supervisor: loader recovery failed (%d)",
            self->loader_recovery_failures);
  if (self->loader_recovery_failures == 3) {
    max_notify(true, "notify.loader.recover_failed");
  }
  schedule_next(self, recovery_backoff_ms(self->loader_recovery_failures));
}

void on_util_recovery_failed(SupervisorState *self) {
  self->phase = SupervisorPhase::Monitor;
  self->tracked_pid = -1;
  self->phase_ticks = 0;
  ++self->util_recovery_failures;
  LOG_ERROR("runtime supervisor: util recovery failed (%d)",
            self->util_recovery_failures);
  if (self->util_recovery_failures == 3) {
    max_notify(true, "notify.util.restart_failed");
  }
  schedule_next(self, recovery_backoff_ms(self->util_recovery_failures));
}

void begin_util_spawn(SupervisorState *self) {
  if (!elfldr_remote_max_available()) {
    on_util_recovery_failed(self);
    return;
  }

  char util_path[256] = {};
  if (!max_runtime_bin_verify(MAX_RUNTIME_BIN_UTIL, util_path,
                                sizeof(util_path))) {
    LOG_ERROR("runtime supervisor: staged %s failed integrity verification",
              MAX_RUNTIME_BIN_UTIL);
    on_util_recovery_failed(self);
    return;
  }

  max_ready_clear(MAX_READY_UTIL);
  const pid_t spawned_pid =
      elfldr_remote_max_launch_file_get_pid(util_path, nullptr);
  if (spawned_pid <= 1) {
    LOG_ERROR("runtime supervisor: private :9020 returned invalid util pid=%d",
              static_cast<int>(spawned_pid));
    on_util_recovery_failed(self);
    return;
  }

  self->phase = SupervisorPhase::WaitingUtilReady;
  self->tracked_pid = spawned_pid;
  self->phase_ticks = 0;
  schedule_next(self, kPollStepMs);
}

void check_util_health(SupervisorState *self) {
  bool util_healthy = util_running();
  if (util_healthy && !daemon_power_state_is_sleeping()) {
    if (probe_util_ipc_alive()) {
      self->util_ipc_failures = 0;
    } else {
      const pid_t util_pid = runtime_owned_util_pid();
      ++self->util_ipc_failures;
      LOG_WARN("runtime supervisor: util pid=%d IPC probe failed (%d/%d)",
               static_cast<int>(util_pid), self->util_ipc_failures,
               kUtilIpcFailureThreshold);
      if (self->util_ipc_failures == 1 && util_pid > 1) {
        (void)kill(util_pid, SIGUSR1);
      }
      if (self->util_ipc_failures >= kUtilIpcFailureThreshold) {
        if (util_pid > 1) {
          LOG_WARN("runtime supervisor: stopping util pid=%d (IPC unresponsive)",
                   static_cast<int>(util_pid));
          (void)kill(util_pid, SIGKILL);
        }
        self->util_ipc_failures = 0;
        if (!self->util_outage_notified) {
          max_notify(true, "notify.util.restarting");
          self->util_outage_notified = true;
        }
        if (util_pid > 1 && max_proc_is_alive(util_pid)) {
          self->phase = SupervisorPhase::StoppingOldUtil;
          self->tracked_pid = util_pid;
          self->phase_ticks = 0;
          schedule_next(self, kPollStepMs);
          return;
        }
        if (max_ready_matches_pid(MAX_READY_UTIL, util_pid))
          max_ready_clear(MAX_READY_UTIL);
        begin_util_spawn(self);
        return;
      }
    }
  }

  if (!util_healthy) {
    if (!self->util_outage_notified) {
      max_notify(true, "notify.util.restarting");
      self->util_outage_notified = true;
    }
    const pid_t stale_pid = runtime_owned_util_pid();
    if (stale_pid > 1) {
      LOG_WARN("runtime supervisor: stopping stale util pid=%d",
               static_cast<int>(stale_pid));
      (void)kill(stale_pid, SIGKILL);
      if (max_proc_is_alive(stale_pid)) {
        self->phase = SupervisorPhase::StoppingOldUtil;
        self->tracked_pid = stale_pid;
        self->phase_ticks = 0;
        schedule_next(self, kPollStepMs);
        return;
      }
      if (max_ready_matches_pid(MAX_READY_UTIL, stale_pid))
        max_ready_clear(MAX_READY_UTIL);
    }
    begin_util_spawn(self);
    return;
  }

  self->util_recovery_failures = 0;
  self->util_outage_notified = false;
  schedule_next(self, kHealthyIntervalMs);
}

void on_supervisor_timer(uintptr_t, void *opaque) {
  auto *self = static_cast<SupervisorState *>(opaque);
  if (!self || !self->reactor ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }

  switch (self->phase) {
  case SupervisorPhase::StoppingOldLoader: {
    if (self->tracked_pid > 1 && max_proc_is_alive(self->tracked_pid)) {
      if (++self->phase_ticks < kProcessExitMaxTicks) {
        schedule_next(self, kPollStepMs);
        return;
      }
      LOG_INFO("runtime supervisor: private elfldr pid=%d did not exit",
               static_cast<int>(self->tracked_pid));
      on_loader_recovery_failed(self);
      return;
    }
    if (!send_private_loader_to_9021()) {
      on_loader_recovery_failed(self);
      return;
    }
    self->phase = SupervisorPhase::WaitingLoaderReady;
    self->tracked_pid = -1;
    self->phase_ticks = 0;
    schedule_next(self, kPollStepMs);
    return;
  }

  case SupervisorPhase::WaitingLoaderReady: {
    if (elfldr_remote_max_available()) {
      const pid_t pid = private_loader_pid();
      if (pid > 1) {
        LOG_INFO("runtime supervisor: private elfldr ready pid=%d",
                 static_cast<int>(pid));
        max_notify(true, "notify.loader.recovered");
        self->phase = SupervisorPhase::Monitor;
        self->loader_check_failures = 0;
        self->loader_recovery_failures = 0;
        self->loader_outage_notified = false;
        self->loader_busy_since = 0;
        check_util_health(self);
        return;
      }
    }
    if (++self->phase_ticks < kLoaderReadyMaxTicks) {
      schedule_next(self, kPollStepMs);
      return;
    }
    on_loader_recovery_failed(self);
    return;
  }

  case SupervisorPhase::StoppingOldUtil: {
    if (self->tracked_pid > 1 && max_proc_is_alive(self->tracked_pid) &&
        ++self->phase_ticks < kProcessExitMaxTicks) {
      schedule_next(self, kPollStepMs);
      return;
    }
    if (self->tracked_pid > 1 &&
        max_ready_matches_pid(MAX_READY_UTIL, self->tracked_pid)) {
      max_ready_clear(MAX_READY_UTIL);
    }
    begin_util_spawn(self);
    return;
  }

  case SupervisorPhase::WaitingUtilReady: {
    const pid_t spawned_pid = self->tracked_pid;
    if (spawned_pid <= 1 || !max_proc_is_alive(spawned_pid)) {
      LOG_WARN("runtime supervisor: spawned util pid=%d exited before ready",
               static_cast<int>(spawned_pid));
      on_util_recovery_failed(self);
      return;
    }
    if (max_ready_matches_pid(MAX_READY_UTIL, spawned_pid) &&
        process_has_name(spawned_pid, "max_util.elf")) {
      LOG_INFO("runtime supervisor: util recovered through private :9020");
      max_notify(true, "notify.util.restarted");
      self->phase = SupervisorPhase::Monitor;
      self->tracked_pid = -1;
      self->phase_ticks = 0;
      self->util_recovery_failures = 0;
      self->util_ipc_failures = 0;
      self->util_outage_notified = false;
      schedule_next(self, kHealthyIntervalMs);
      return;
    }
    if (++self->phase_ticks < kUtilReadyMaxTicks) {
      schedule_next(self, kPollStepMs);
      return;
    }
    LOG_WARN("runtime supervisor: util pid=%d ready timeout; terminating",
             static_cast<int>(spawned_pid));
    (void)kill(spawned_pid, SIGKILL);
    if (max_ready_matches_pid(MAX_READY_UTIL, spawned_pid))
      max_ready_clear(MAX_READY_UTIL);
    on_util_recovery_failed(self);
    return;
  }

  case SupervisorPhase::Monitor: {
    const pid_t pid = private_loader_pid();
    const bool busy = private_loader_busy(pid);
    bool busy_timed_out = false;
    if (busy) {
      const uint64_t now = monotonic_seconds();
      if (self->loader_busy_since == 0)
        self->loader_busy_since = now;
      busy_timed_out =
          now != 0 && self->loader_busy_since != 0 &&
          now - self->loader_busy_since >= kLoaderBusyGraceSeconds;
    } else {
      self->loader_busy_since = 0;
    }

    /* Check the local .busy marker BEFORE opening a TCP probe to :9020:
     * max_elfldr is single-threaded during synchronous ELF spawns, so probing
     * TCP while busy stalls the shared housekeeping reactor for 2s in recv()
     * and leaves dead ping sockets in :9020's listen backlog. */
    if (busy && !busy_timed_out) {
      self->loader_check_failures = 0;
      schedule_next(self, kRetryIntervalMs);
      return;
    }

    if (!elfldr_remote_max_available()) {
      if (busy_timed_out) {
        LOG_INFO("runtime supervisor: private elfldr busy for >= %llu s; forcing recovery",
                 static_cast<unsigned long long>(kLoaderBusyGraceSeconds));
      }

      if (++self->loader_check_failures < kLoaderFailureThreshold) {
        schedule_next(self, kRetryIntervalMs);
        return;
      }

      if (!self->loader_outage_notified) {
        max_notify(true, "notify.loader.recovering");
        self->loader_outage_notified = true;
      }

      if (pid > 1) {
        if (private_loader_busy(pid) && !busy_timed_out) {
          self->loader_check_failures = 0;
          schedule_next(self, kRetryIntervalMs);
          return;
        }
        LOG_INFO("runtime supervisor: stopping unresponsive private elfldr pid=%d",
                 static_cast<int>(pid));
        if (kill(pid, SIGKILL) != 0 && errno != ESRCH) {
          LOG_ERROR("runtime supervisor: kill(%d) failed: %s",
                    static_cast<int>(pid), strerror(errno));
          on_loader_recovery_failed(self);
          return;
        }
        if (max_proc_is_alive(pid)) {
          self->phase = SupervisorPhase::StoppingOldLoader;
          self->tracked_pid = pid;
          self->phase_ticks = 0;
          schedule_next(self, kPollStepMs);
          return;
        }
      }

      if (!send_private_loader_to_9021()) {
        on_loader_recovery_failed(self);
        return;
      }
      self->phase = SupervisorPhase::WaitingLoaderReady;
      self->tracked_pid = -1;
      self->phase_ticks = 0;
      schedule_next(self, kPollStepMs);
      return;
    }

    if (busy_timed_out) {
      unlink(MAX_SYSTEM_TMP_ELFLDR_BUSY);
    }
    self->loader_check_failures = 0;
    self->loader_recovery_failures = 0;
    self->loader_outage_notified = false;
    self->loader_busy_since = 0;
    check_util_health(self);
    return;
  }
  }
}

} // namespace

pid_t runtime_owned_util_pid() {
  return owned_ready_process_pid(MAX_READY_UTIL, "max_util.elf");
}

pid_t runtime_owned_private_loader_pid() { return private_loader_pid(); }

void runtime_supervisor_attach(
    max::lifecycle::KqueueReactor &reactor) noexcept {
  g_sup.reset();
  g_sup.reactor = &reactor;
  LOG_INFO("runtime supervisor attached (:9021 recovery -> :9020 -> util)");
  schedule_next(&g_sup, 50);
}

void runtime_supervisor_detach(
    max::lifecycle::KqueueReactor &reactor) noexcept {
  reactor.cancel_timer(max::daemon::housekeeping::kTimerRuntimeSupervisor);
  if (g_sup.reactor == &reactor) {
    g_sup.reactor = nullptr;
  }
}
