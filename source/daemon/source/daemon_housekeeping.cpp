/* Copyright (C) 2026 MaxHEN */

#include "daemon_housekeeping.hpp"
#include "daemon_ops.hpp"

#include <max/log.h>
#include <max/settings.hpp>

#include <atomic>
#include <mutex>

namespace max::daemon::housekeeping {
namespace {

constexpr uint32_t kConfigDebounceMs = 150;
constexpr const char *kConfigDirectory = "/data/MaxHEN";

std::mutex g_mutex;
bool g_started = false;

max::lifecycle::KqueueReactor &shared_reactor() noexcept {
  static max::lifecycle::KqueueReactor instance;
  return instance;
}

void on_config_debounce_timer(uintptr_t, void *) {
  if (g_stack_shutting_down.load(std::memory_order_acquire))
    return;
  (void)load_settings(/*force=*/false);
}

void on_config_dir_vnode(uintptr_t, uint32_t, void *) {
  if (g_stack_shutting_down.load(std::memory_order_acquire))
    return;
  (void)shared_reactor().set_oneshot_timer(kTimerConfigDirDebounce,
                                           kConfigDebounceMs,
                                           on_config_debounce_timer, nullptr);
}

} // namespace

max::lifecycle::KqueueReactor &reactor() noexcept {
  return shared_reactor();
}

bool start() noexcept {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (g_started)
    return true;

  auto &r = shared_reactor();
  if (!r.start("max_housekeep")) {
    LOG_ERROR("[housekeeping] failed to start KqueueReactor");
    return false;
  }

  (void)r.set_vnode_watch(
      kVnodeConfigDir, kConfigDirectory, /*is_directory=*/true,
      max::lifecycle::KqueueReactor::kDefaultVnodeFlags, on_config_dir_vnode,
      nullptr, /*ensure_dir=*/true, /*auto_reopen_ms=*/2000);

  control_tcp_attach(r);
  fan_maintenance_attach(r);
  resume_recovery_attach(r);
  runtime_supervisor_attach(r);

  g_started = true;
  LOG_INFO("[housekeeping] unified kqueue service started");
  return true;
}

void stop() noexcept {
  std::lock_guard<std::mutex> lock(g_mutex);
  if (!g_started)
    return;

  auto &r = shared_reactor();
  runtime_supervisor_detach(r);
  resume_recovery_detach(r);
  fan_maintenance_detach(r);
  control_tcp_detach(r);
  r.cancel_timer(kTimerConfigDirDebounce);
  r.remove_vnode_watch(kVnodeConfigDir);
  r.stop();

  g_started = false;
  LOG_INFO("[housekeeping] unified kqueue service stopped");
}

} // namespace max::daemon::housekeeping
