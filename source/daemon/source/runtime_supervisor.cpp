/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Non-blocking kqueue EVFILT_TIMER runtime dependency supervisor:
 *   external :9021 (bootstrap/recovery) -> private :9020 -> util
 *
 * Thin KqueueReactor/OS adapter over pure RuntimeSupervisorEngine::step().
 */

#include "daemon_housekeeping.hpp"
#include "daemon_ops.hpp"
#include "daemon_power_state.hpp"
#include "runtime_supervisor_engine.hpp"

#include <elfldr_remote.h>
#include <max/elfldr.h>
#include <max/ipc_client.hpp>
#include <max/log.h>
#include <max/notify.h>
#include <max/proc_query.h>
#include <max/ready.h>
#include <max/runtime_bins.h>
#include <max/system_tmp.h>
#include <msg.hpp>

#include <atomic>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <time.h>
#include <unistd.h>

extern "C" {
int sceKernelGetProcessName(int pid, char *name);
}

namespace {

constexpr int kUtilIpcProbeTimeoutMs = 2000;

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

pid_t private_loader_pid_impl() {
  const pid_t recorded = read_pid_marker(MAX_SYSTEM_TMP_ELFLDR_STATE);
  if (process_has_name(recorded, "max_elfldr.elf"))
    return recorded;
  if (recorded > 1)
    unlink(MAX_SYSTEM_TMP_ELFLDR_STATE);
  return -1;
}

bool private_loader_busy_impl(pid_t loader_pid) {
  const pid_t busy_pid = read_pid_marker(MAX_SYSTEM_TMP_ELFLDR_BUSY);
  if (busy_pid <= 1)
    return false;
  if (!process_has_name(busy_pid, "max_elfldr.elf")) {
    unlink(MAX_SYSTEM_TMP_ELFLDR_BUSY);
    return false;
  }
  return loader_pid <= 1 || busy_pid == loader_pid;
}

bool probe_util_ipc_alive() {
  static IPC_Client probe(UTIL_IPC_SOC, /*util_daemon=*/true,
                          kUtilIpcProbeTimeoutMs);
  std::string out;
  return probe.ipc_send_command(BREW_UTIL_TEST_CONNECTION, out, "",
                                kUtilIpcProbeTimeoutMs);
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
  LOG_INFO(
      "runtime supervisor: launching verified private elfldr (%zu B) via :9021",
      loader_size);
  const bool sent = elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, loader_elf,
                                                loader_size);
  std::free(loader_elf);
  if (!sent)
    LOG_ERROR("runtime supervisor: failed to send private elfldr to :9021");
  return sent;
}

pid_t spawn_util_impl() {
  char util_path[256] = {};
  if (!max_runtime_bin_verify(MAX_RUNTIME_BIN_UTIL, util_path,
                              sizeof(util_path))) {
    LOG_ERROR("runtime supervisor: staged %s failed integrity verification",
              MAX_RUNTIME_BIN_UTIL);
    return -1;
  }
  const pid_t spawned =
      elfldr_remote_max_launch_file_get_pid(util_path, nullptr);
  if (spawned <= 1) {
    LOG_ERROR("runtime supervisor: private :9020 returned invalid util pid=%d",
              static_cast<int>(spawned));
  }
  return spawned;
}

struct SupervisorBinding {
  max::daemon::supervisor::RuntimeSupervisorEngine engine;
  max::lifecycle::KqueueReactor *reactor = nullptr;
};

SupervisorBinding g_sup;

void on_supervisor_timer(uintptr_t, void *opaque);

void schedule_next(SupervisorBinding *self, uint32_t delay_ms) {
  if (!self || !self->reactor ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }
  (void)self->reactor->set_oneshot_timer(
      max::daemon::housekeeping::kTimerRuntimeSupervisor, delay_ms,
      on_supervisor_timer, self);
}

void on_supervisor_timer(uintptr_t, void *opaque) {
  auto *self = static_cast<SupervisorBinding *>(opaque);
  if (!self || !self->reactor ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }

  using namespace max::daemon::supervisor;
  const uint64_t now = monotonic_seconds();
  ProbeSnapshot snap{};
  snap.sleeping = daemon_power_state_is_sleeping();
  snap.loader_pid = private_loader_pid_impl();
  snap.loader_alive = snap.loader_pid > 1 && max_proc_is_alive(snap.loader_pid);
  snap.loader_busy = private_loader_busy_impl(snap.loader_pid);

  const pid_t tracked = self->engine.tracked_pid();
  snap.tracked_pid_alive = tracked > 1 && max_proc_is_alive(tracked);

  if (self->engine.should_probe_9020(now, snap.loader_busy))
    snap.loader_9020_available = elfldr_remote_max_available();

  snap.util_pid = owned_ready_process_pid(MAX_READY_UTIL, "max_util.elf");
  snap.util_alive = snap.util_pid > 1 && max_proc_is_alive(snap.util_pid);
  if (self->engine.phase() == SupervisorPhase::WaitingUtilReady &&
      tracked > 1) {
    snap.util_ready = max_ready_matches_pid(MAX_READY_UTIL, tracked) &&
                      process_has_name(tracked, "max_util.elf");
  }
  if (snap.loader_9020_available && snap.util_pid > 1 && !snap.sleeping &&
      (self->engine.phase() == SupervisorPhase::Monitor ||
       self->engine.phase() == SupervisorPhase::WaitingLoaderReady)) {
    snap.util_ipc_alive = probe_util_ipc_alive();
  }

  SupervisorAction act = self->engine.step(now, snap);
  if (act.notify_key)
    max_notify(true, act.notify_key);
  if (act.clear_loader_busy)
    unlink(MAX_SYSTEM_TMP_ELFLDR_BUSY);
  if (act.kill_pid > 1 && act.kill_sig != 0) {
    if (kill(act.kill_pid, act.kill_sig) != 0 && errno != ESRCH) {
      LOG_ERROR("runtime supervisor: kill(%d, %d) failed: %s",
                static_cast<int>(act.kill_pid), act.kill_sig, strerror(errno));
      SupervisorAction fail = self->engine.on_kill_failed();
      if (fail.notify_key)
        max_notify(true, fail.notify_key);
      schedule_next(self, fail.next_delay_ms);
      return;
    }
  }
  if (act.clear_util_ready)
    max_ready_clear(MAX_READY_UTIL);

  uint32_t next_ms = act.next_delay_ms;
  if (act.send_loader_9021) {
    SupervisorAction res =
        self->engine.on_loader_send_result(send_private_loader_to_9021());
    if (res.notify_key)
      max_notify(true, res.notify_key);
    next_ms = res.next_delay_ms;
  } else if (act.spawn_util) {
    SupervisorAction res = self->engine.on_util_spawn_result(spawn_util_impl());
    if (res.notify_key)
      max_notify(true, res.notify_key);
    next_ms = res.next_delay_ms;
  }

  schedule_next(self, next_ms);
}

} // namespace

pid_t runtime_owned_util_pid() {
  return owned_ready_process_pid(MAX_READY_UTIL, "max_util.elf");
}

pid_t runtime_owned_private_loader_pid() { return private_loader_pid_impl(); }

void runtime_supervisor_attach(
    max::lifecycle::KqueueReactor &reactor) noexcept {
  g_sup.engine.reset();
  g_sup.reactor = &reactor;
  LOG_INFO("runtime supervisor attached (:9021 recovery -> :9020 -> util)");
  schedule_next(&g_sup, 50);
}

void runtime_supervisor_detach(
    max::lifecycle::KqueueReactor &reactor) noexcept {
  reactor.cancel_timer(max::daemon::housekeeping::kTimerRuntimeSupervisor);
  if (g_sup.reactor == &reactor)
    g_sup.reactor = nullptr;
}
