/* Copyright (C) 2025-2026 MaxHEN / LightningMods
 *
 * kqueue EVFILT_TIMER power-state & resume coordinator (zero 100ms usleep
 * polling thread). Uses 1000ms cadence while awake, 250ms while in standby, and
 * a non-blocking EVFILT_TIMER state machine for post-resume listener recovery.
 */

#include "daemon_housekeeping.hpp"
#include "daemon_mem_scan.hpp"
#include "daemon_ntfs.hpp"
#include "daemon_ops.hpp"
#include "daemon_power_state.hpp"
#include "game_profiles.hpp"
#include "globalconf.hpp"
#include "plugin_ipc_server.hpp"
#include "plugin_manager_runtime.hpp"
#include "sprx_plugin_manager_runtime.hpp"

#include <max/platform.h>
#include <max/proc_query.h>

#include <atomic>
#include <csignal>
#include <thread>
#include <unistd.h>

#if !defined(__ORBIS__) && !defined(PS4)
extern "C" int sceSystemStateMgrTurnOff(void);
#else
void signal_ps4_payload_servers(int sig) {
  static constexpr const char *kServers[] = {
      "ftpsrv.elf", "klogsrv.elf", "shsrv.elf", "gdbsrv.elf", "rpcsrv.elf"};
  for (const char *name : kServers) {
    const pid_t pid = max_find_pid(name);
    if (pid > 1)
      (void)::kill(pid, sig);
  }
}
#endif

namespace {

constexpr uint32_t kAwakeCheckMs = 1000;
constexpr uint32_t kStandbyCheckMs = 250;
constexpr uint32_t kSettleDelayMs = 2500;
constexpr uint32_t kListenerPollMs = 100;
constexpr int kMaxListenerWaitTicks = 30;

enum class ResumePhase : uint8_t {
  Monitoring = 0,
  Settling = 1,
  WaitingListeners = 2,
};

struct ResumeCoordinator {
  max::lifecycle::KqueueReactor *reactor = nullptr;
  ResumePhase phase = ResumePhase::Monitoring;
  int listener_wait_ticks = 0;
  bool was_sleeping = false;
};

ResumeCoordinator g_resume;

bool listeners_ready() {
  return control_tcp_is_listening() && crit_ipc_is_listening() &&
         max::daemon::plugin_ipc::is_listening();
}

void finish_listener_recovery(bool ready) {
  LOG_INFO("rest: listener recovery %s (tcp9048=%d crit_ipc=%d plugin_ipc=%d)",
           ready ? "ready" : "pending", control_tcp_is_listening() ? 1 : 0,
           crit_ipc_is_listening() ? 1 : 0,
           max::daemon::plugin_ipc::is_listening() ? 1 : 0);

  if (max::daemon::plugin_ipc::is_listening()) {
    /* plugin_ipc restart closes every stream; restart managed processes so
     * their SDK clients perform HELLO again on a fresh connection. */
    max::daemon::plugins::stop();
    max::daemon::plugins::start();
    max::daemon::sprx_plugins::reconcile();
  }

  /* Re-assert fan threshold on resume and compensate toolbox if needed. */
  fan_maintenance_notify_config_changed();
  toolbox_on_resume();

  /* Re-sync wall clock after rest mode; retry briefly while network reconnects. */
  if (g_settings.snapshot().ntp_auto_sync) {
    std::thread([]() {
      for (int attempt = 0; attempt < 12; ++attempt) {
        if (g_stack_shutting_down.load(std::memory_order_acquire))
          return;
        if (sync_system_clock_ntp(nullptr, nullptr)) {
          LOG_INFO("rest: clock synced via NTP (attempt %d)", attempt + 1);
          return;
        }
        ::sleep(5);
      }
      LOG_WARN("rest: clock sync via NTP timed out after 60s");
    }).detach();
  }
}

void on_resume_timer(uintptr_t, void *opaque) {
  auto *self = static_cast<ResumeCoordinator *>(opaque);
  if (!self || !self->reactor ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }

  switch (self->phase) {
  case ResumePhase::Monitoring: {
    const DaemonPowerState power_state = daemon_power_state_get();
    const bool sleeping = daemon_power_state_is_sleeping(power_state);
    if (sleeping && !self->was_sleeping) {
      LOG_INFO("rest: entering standby; pausing freezes, flushing NTFS/playtime, syncing FS");
      max::daemon::mem_scan::clear_freezes();
      max::daemon::game_profiles::on_game_exited("");
      max::daemon::ntfs_mgr::unmount_all();
      ::sync();
#if !defined(__ORBIS__) && !defined(PS4)
      if (g_settings.snapshot().power_skip_rest) {
        LOG_INFO("rest: power.skip_rest enabled; turning off instead of rest mode");
        (void)sceSystemStateMgrTurnOff();
      }
#else
      signal_ps4_payload_servers(SIGSTOP);
#endif
    }
    self->was_sleeping = sleeping;
    if (toolbox_poll_resume_recovery(
            sleeping, power_state == DaemonPowerState::Working)) {
      if (g_settings.snapshot().debug_no_rest) {
        LOG_INFO("rest: debug.no_rest enabled; exiting cleanly on wake");
        ::_exit(0);
      }
#if defined(__ORBIS__) || defined(PS4)
      signal_ps4_payload_servers(SIGCONT);
#endif
      LOG_INFO("rest: WORKING transition; starting recovery transaction");
      self->phase = ResumePhase::Settling;
      (void)self->reactor->set_oneshot_timer(
          max::daemon::housekeeping::kTimerPowerResume, kSettleDelayMs,
          on_resume_timer, self);
      return;
    }
    const uint32_t next_ms = sleeping ? kStandbyCheckMs : kAwakeCheckMs;
    (void)self->reactor->set_oneshot_timer(
        max::daemon::housekeeping::kTimerPowerResume, next_ms,
        on_resume_timer, self);
    return;
  }

  case ResumePhase::Settling: {
    restart_crit_ipc_server();
    control_tcp_restart();
    max::daemon::plugin_ipc::restart();
    const pid_t util_pid = runtime_owned_util_pid();
    if (util_pid > 1) {
      LOG_INFO("rest: signaling util pid=%d (SIGUSR1) to rebind IPC socket",
               static_cast<int>(util_pid));
      (void)kill(util_pid, SIGUSR1);
    }
    if (listeners_ready()) {
      finish_listener_recovery(true);
      self->phase = ResumePhase::Monitoring;
      (void)self->reactor->set_oneshot_timer(
          max::daemon::housekeeping::kTimerPowerResume, kAwakeCheckMs,
          on_resume_timer, self);
      return;
    }
    self->phase = ResumePhase::WaitingListeners;
    self->listener_wait_ticks = 0;
    (void)self->reactor->set_oneshot_timer(
        max::daemon::housekeeping::kTimerPowerResume, kListenerPollMs,
        on_resume_timer, self);
    return;
  }

  case ResumePhase::WaitingListeners: {
    const bool ready = listeners_ready();
    if (!ready && ++self->listener_wait_ticks < kMaxListenerWaitTicks) {
      (void)self->reactor->set_oneshot_timer(
          max::daemon::housekeeping::kTimerPowerResume, kListenerPollMs,
          on_resume_timer, self);
      return;
    }
    finish_listener_recovery(ready);
    self->phase = ResumePhase::Monitoring;
    (void)self->reactor->set_oneshot_timer(
        max::daemon::housekeeping::kTimerPowerResume, kAwakeCheckMs,
        on_resume_timer, self);
    return;
  }
  }
}

void on_notify_deferred_task(void *opaque) {
  auto *self = static_cast<ResumeCoordinator *>(opaque);
  if (!self || !self->reactor || self->phase != ResumePhase::Monitoring ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }
  (void)self->reactor->set_oneshot_timer(
      max::daemon::housekeeping::kTimerPowerResume, kStandbyCheckMs,
      on_resume_timer, self);
}

} // namespace

void resume_recovery_attach(max::lifecycle::KqueueReactor &reactor) noexcept {
  g_resume.reactor = &reactor;
  g_resume.phase = ResumePhase::Monitoring;
  g_resume.listener_wait_ticks = 0;
  (void)reactor.set_oneshot_timer(
      max::daemon::housekeeping::kTimerPowerResume, kAwakeCheckMs,
      on_resume_timer, &g_resume);
}

void resume_recovery_detach(max::lifecycle::KqueueReactor &reactor) noexcept {
  reactor.cancel_timer(max::daemon::housekeeping::kTimerPowerResume);
  if (__atomic_load_n(&g_resume.reactor, __ATOMIC_ACQUIRE) == &reactor) {
    __atomic_store_n(&g_resume.reactor,
                     static_cast<max::lifecycle::KqueueReactor *>(nullptr),
                     __ATOMIC_RELEASE);
  }
}

void resume_recovery_notify_deferred() noexcept {
  auto *reactor = __atomic_load_n(&g_resume.reactor, __ATOMIC_ACQUIRE);
  if (reactor && reactor->is_running()) {
    (void)reactor->post(on_notify_deferred_task, &g_resume);
  }
}
