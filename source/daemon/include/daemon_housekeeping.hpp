/* Copyright (C) 2026 MaxHEN
 *
 * Unified kqueue-backed housekeeping service for the crit daemon.
 * Consolidates power/resume coordination, runtime dependency supervision,
 * event-driven fan threshold maintenance, TCP :9048 control listener, config
 * directory auto-reload, and plugin directory vnode watching onto one joinable
 * KqueueReactor thread.
 */
#pragma once

#include <cstdint>
#include <max/kqueue_reactor.hpp>

namespace max::daemon::housekeeping {

enum TimerId : uintptr_t {
  kTimerPowerResume = 1,
  kTimerRuntimeSupervisor = 2,
  kTimerFanMaintenance = 3,
  kTimerControlTcpRetry = 4,
  kTimerPluginDirDebounce = 10,
  kTimerPluginDirFallback = 11,
  kTimerConfigDirDebounce = 12,
  kTimerAutoTimeSync = 13,
  kTimerDirectEth = 14,
};

enum VnodeWatchId : uintptr_t {
  kVnodePluginDir = 1,
  kVnodeConfigDir = 2,
};

/** Start the shared housekeeping KqueueReactor and attach all subsystems. */
bool start() noexcept;

/** Detach all subsystems and join the housekeeping KqueueReactor thread. */
void stop() noexcept;

/** Shared reactor instance (valid before/during/after start for registration). */
max::lifecycle::KqueueReactor &reactor() noexcept;

} // namespace max::daemon::housekeeping

void resume_recovery_attach(max::lifecycle::KqueueReactor &reactor) noexcept;
void resume_recovery_detach(max::lifecycle::KqueueReactor &reactor) noexcept;
void resume_recovery_notify_deferred() noexcept;

void runtime_supervisor_attach(
    max::lifecycle::KqueueReactor &reactor) noexcept;
void runtime_supervisor_detach(
    max::lifecycle::KqueueReactor &reactor) noexcept;

void fan_maintenance_attach(max::lifecycle::KqueueReactor &reactor) noexcept;
void fan_maintenance_detach(max::lifecycle::KqueueReactor &reactor) noexcept;
void fan_maintenance_notify_config_changed() noexcept;

void control_tcp_attach(max::lifecycle::KqueueReactor &reactor) noexcept;
void control_tcp_detach(max::lifecycle::KqueueReactor &reactor) noexcept;

void direct_eth_attach(max::lifecycle::KqueueReactor &reactor) noexcept;
void direct_eth_detach(max::lifecycle::KqueueReactor &reactor) noexcept;
void direct_eth_notify_config_changed() noexcept;
