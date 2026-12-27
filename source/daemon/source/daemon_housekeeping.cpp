/* Copyright (C) 2026 MaxHEN */

#include "daemon_housekeeping.hpp"
#include "daemon_ops.hpp"
#include "globalconf.hpp"

#include <max/log.h>
#include <max/settings.hpp>

#include <atomic>
#include <mutex>
#include <pthread.h>

namespace max::daemon::housekeeping {
namespace {

constexpr uint32_t kConfigDebounceMs = 150;
constexpr uint32_t kNtpInitialDelayMs = 3000;
constexpr uint32_t kNtpRetryDelayMs = 30000;
constexpr uint32_t kNtpRefreshIntervalMs = 6u * 3600u * 1000u;
constexpr int kNtpMaxBootRetries = 10;
constexpr const char *kConfigDirectory = "/data/MaxHEN";

std::mutex g_mutex;
bool g_started = false;
std::atomic<int> g_ntp_retries{0};
std::atomic<bool> g_ntp_in_flight{false};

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

void on_ntp_sync_timer(uintptr_t, void *);

void *ntp_sync_worker(void *) {
  int64_t unix_sec = 0;
  std::string utc;
  std::string err;
  const bool ok = sync_system_clock_ntp(&unix_sec, &utc, &err);
  g_ntp_in_flight.store(false, std::memory_order_release);
  if (g_stack_shutting_down.load(std::memory_order_acquire))
    return nullptr;
  if (ok) {
    g_ntp_retries.store(0, std::memory_order_release);
    LOG_INFO("[time-sync] Auto-synced system clock: %s", utc.c_str());
    (void)shared_reactor().set_oneshot_timer(
        kTimerAutoTimeSync, kNtpRefreshIntervalMs, on_ntp_sync_timer, nullptr);
  } else {
    const int n = g_ntp_retries.fetch_add(1, std::memory_order_acq_rel) + 1;
    const uint32_t next_ms =
        (n <= kNtpMaxBootRetries) ? kNtpRetryDelayMs : kNtpRefreshIntervalMs;
    LOG_DEBUG("[time-sync] NTP sync attempt %d failed (%s); retry in %u ms", n,
              err.c_str(), next_ms);
    (void)shared_reactor().set_oneshot_timer(kTimerAutoTimeSync, next_ms,
                                             on_ntp_sync_timer, nullptr);
  }
  return nullptr;
}

void on_ntp_sync_timer(uintptr_t, void *) {
  if (g_stack_shutting_down.load(std::memory_order_acquire))
    return;
  if (!g_settings.snapshot().ntp_auto_sync) {
    (void)shared_reactor().set_oneshot_timer(
        kTimerAutoTimeSync, kNtpRefreshIntervalMs, on_ntp_sync_timer, nullptr);
    return;
  }
  if (g_ntp_in_flight.exchange(true, std::memory_order_acq_rel))
    return;
  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, ntp_sync_worker, nullptr) != 0)
    g_ntp_in_flight.store(false, std::memory_order_release);
  pthread_attr_destroy(&attr);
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
  direct_eth_attach(r);
  resume_recovery_attach(r);
  runtime_supervisor_attach(r);

  g_ntp_retries.store(0, std::memory_order_release);
  (void)r.set_oneshot_timer(kTimerAutoTimeSync, kNtpInitialDelayMs,
                            on_ntp_sync_timer, nullptr);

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
  direct_eth_detach(r);
  fan_maintenance_detach(r);
  control_tcp_detach(r);
  r.cancel_timer(kTimerAutoTimeSync);
  r.cancel_timer(kTimerConfigDirDebounce);
  r.remove_vnode_watch(kVnodeConfigDir);
  r.stop();

  g_started = false;
  LOG_INFO("[housekeeping] unified kqueue service stopped");
}

} // namespace max::daemon::housekeeping
