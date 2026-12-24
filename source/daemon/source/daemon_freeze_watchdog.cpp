/* Copyright (C) 2026 MaxHEN
 *
 * Multi-signal freeze watchdog implementation.
 */
#include "daemon_freeze_watchdog.hpp"

#ifndef MAX_HOST_TEST
#include "atomic_fs.hpp"
#include "crash_detection_engine.hpp"
#include "daemon_klog.hpp"
#include "daemon_ops.hpp"
#include "daemon_power_state.hpp"
#include "max_thread.hpp"
#include "plugin_ui_bridge_server.hpp"
#include <max/freeze_hb.h>
#include <max/log.h>

#include <atomic>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace max::daemon::freeze_watchdog {

FreezeEvalResult FreezePolicy::evaluate(const FreezeEvalInput &in) {
  FreezeEvalResult res{};
  if (fired_)
    return res;

  if (in.is_sleeping) {
    shellui_stall_since_ms_ = 0;
    game_stall_since_ms_ = 0;
    seen_game_live_ = false;
    return res;
  }

  if (in.shellui_hb_mono_ms > 0) {
    if (!seen_shellui_hb_ || in.shellui_hb_mono_ms != last_shellui_hb_ms_) {
      seen_shellui_hb_ = true;
      last_shellui_hb_ms_ = in.shellui_hb_mono_ms;
      shellui_stall_since_ms_ = 0;
    } else if (shellui_stall_since_ms_ == 0) {
      shellui_stall_since_ms_ = in.now_ms;
    }
  }

  if (!in.big_app_running) {
    seen_game_live_ = false;
    game_stall_since_ms_ = 0;
  } else if (in.game_render_live) {
    seen_game_live_ = true;
    game_stall_since_ms_ = 0;
  } else if (seen_game_live_ ||
             (seen_shellui_hb_ && shellui_stall_since_ms_ != 0)) {
    if (game_stall_since_ms_ == 0)
      game_stall_since_ms_ = in.now_ms;
  } else {
    game_stall_since_ms_ = 0;
  }

  if (!in.auto_poweroff)
    return res;

  if (in.vfs_inflight_ms >= kVfsHangThresholdMs) {
    fired_ = true;
    res.triggered = true;
    res.reason = "VFS/storage deadlock";
    return res;
  }

  if (in.big_app_running && game_stall_since_ms_ != 0 &&
      (in.now_ms - game_stall_since_ms_) >= kStallThresholdMs) {
    fired_ = true;
    res.triggered = true;
    res.reason = "In-game GPU/compositor freeze (18s)";
    return res;
  }

  if (seen_shellui_hb_ && shellui_stall_since_ms_ != 0 &&
      (in.now_ms - shellui_stall_since_ms_) >= kStallThresholdMs) {
    fired_ = true;
    res.triggered = true;
    res.reason = "ShellUI compositor freeze (18s)";
    return res;
  }

  return res;
}

uint64_t FreezePolicy::current_shellui_stall_ms(uint64_t now_ms) const {
  if (!seen_shellui_hb_ || shellui_stall_since_ms_ == 0 ||
      now_ms <= shellui_stall_since_ms_)
    return 0;
  return now_ms - shellui_stall_since_ms_;
}

void FreezePolicy::reset() {
  seen_shellui_hb_ = false;
  seen_game_live_ = false;
  last_shellui_hb_ms_ = 0;
  shellui_stall_since_ms_ = 0;
  game_stall_since_ms_ = 0;
  fired_ = false;
}

#ifndef MAX_HOST_TEST
namespace {

constexpr const char *kSessionMarker = "/data/MaxHEN/tmp/.session_active";
constexpr const char *kVfsProbePath = "/data/MaxHEN/tmp/.vfs_hb";

std::atomic<bool> g_unclean_shutdown{false};
std::atomic<bool> g_running{false};
std::atomic<bool> g_vfs_probe_inflight{false};
std::atomic<uint64_t> g_vfs_probe_start_ms{0};
std::atomic<uint64_t> g_last_shellui_stall_ms{0};
std::atomic<bool> g_armed{false};
std::atomic<bool> g_shutting_down{false};
std::atomic<bool> g_shellui_reset_req{false};
pthread_t g_thread{};
bool g_thread_started = false;
TriggerCb g_cb = nullptr;
std::mutex g_mu;

uint64_t mono_ms() noexcept {
  struct timespec ts {};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return static_cast<uint64_t>(ts.tv_sec) * 1000ull +
         static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

void run_vfs_probe_once(uint64_t now_ms) noexcept {
  if (g_vfs_probe_inflight.load(std::memory_order_acquire))
    return;
  g_vfs_probe_start_ms.store(now_ms, std::memory_order_release);
  if (g_vfs_probe_inflight.exchange(true, std::memory_order_acq_rel))
    return;
  const bool spawned = max::daemon::spawn_detached_with_stack(
      []() {
        (void)::mkdir("/data/MaxHEN", 0777);
        (void)::mkdir("/data/MaxHEN/tmp", 0777);
        const int fd =
            ::open(kVfsProbePath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
          const char b = '1';
          (void)::write(fd, &b, 1);
          ::close(fd);
        }
        g_vfs_probe_inflight.store(false, std::memory_order_release);
      },
      256u * 1024u);
  if (!spawned)
    g_vfs_probe_inflight.store(false, std::memory_order_release);
}

void *watchdog_worker(void *) {
  crash_engine::CrashDetectionEngine engine;
  uint64_t last_probe_ms = 0;
  uint32_t suppressed_seq = 0;
  bool suppress_until_new_seq = false;
  bool logged_warning = false;
  {
    uint64_t dummy_ns = 0;
    uint32_t cur_seq = 0;
    if (max_freeze_hb_read(&dummy_ns, &cur_seq) == 0) {
      suppressed_seq = cur_seq;
      suppress_until_new_seq = true;
    }
  }
  while (g_running.load(std::memory_order_acquire)) {
    if (g_shellui_reset_req.exchange(false, std::memory_order_acq_rel)) {
      engine.reset();
      logged_warning = false;
      g_armed.store(false, std::memory_order_release);
      g_last_shellui_stall_ms.store(0, std::memory_order_release);
      uint64_t dummy_ns = 0;
      uint32_t cur_seq = 0;
      if (max_freeze_hb_read(&dummy_ns, &cur_seq) == 0) {
        suppressed_seq = cur_seq;
        suppress_until_new_seq = true;
      }
    }
    const uint64_t now = mono_ms();
    if (now >= last_probe_ms && (now - last_probe_ms) >= 5000) {
      last_probe_ms = now;
      run_vfs_probe_once(now);
    }

    const bool big_app = (get_running_bigapp_id_fast() > 0);
    const bool shellui_connected =
        !big_app && max::daemon::plugin_ui_bridge::is_client_connected();
    uint64_t hb_ns = 0;
    uint32_t hb_seq = 0;
    bool have_hb = shellui_connected &&
                   (max_freeze_hb_read(&hb_ns, &hb_seq) == 0 && hb_ns > 0);
    if (suppress_until_new_seq) {
      if (have_hb && hb_seq != suppressed_seq) {
        suppress_until_new_seq = false;
      } else {
        have_hb = false;
      }
    }
    if (have_hb)
      g_armed.store(true, std::memory_order_release);

    const uint64_t vfs_start =
        g_vfs_probe_start_ms.load(std::memory_order_acquire);
    const uint64_t raw_vfs_inflight =
        (g_vfs_probe_inflight.load(std::memory_order_acquire) &&
         vfs_start > 0 && now > vfs_start)
            ? (now - vfs_start)
            : 0;

    crash_engine::CrashSignals sig{};
    sig.now_ms = now;
    sig.auto_poweroff = get_auto_poweroff_on_freeze();
    sig.is_sleeping = daemon_power_state_is_sleeping();
    sig.is_shutting_down = g_shutting_down.load(std::memory_order_acquire);
    sig.big_app_running = big_app;
    sig.shellui_hb_mono_ms = have_hb ? (hb_ns / 1000000ull) : 0;
    sig.game_render_live = daemon_fps_is_live();
    sig.vfs_inflight_ms = raw_vfs_inflight;
    sig.ipc_alive = big_app || shellui_connected;
    sig.klog = max::daemon::klog::snapshot_fault_flags();

    const crash_engine::CrashDecision dec = engine.evaluate(sig);
    g_last_shellui_stall_ms.store(engine.shellui_stall_ms(now),
                                  std::memory_order_release);

    if (dec.tier == crash_engine::CrashTier::Healthy) {
      logged_warning = false;
    } else if (dec.tier == crash_engine::CrashTier::Warning) {
      if (!logged_warning) {
        logged_warning = true;
        LOG_WARN("[crash-engine] Tier 1 warning (%s); poweroff suppressed (total=%u)",
                 dec.reason.c_str(), dec.suppressed_false_positives);
      }
    } else if (dec.tier == crash_engine::CrashTier::SoftHang) {
      if (dec.write_blackbox) {
        LOG_WARN("[crash-engine] Tier 2 soft hang (conf=%d%%): %s",
                 dec.confidence, dec.reason.c_str());
        (void)max::daemon::klog::capture_crash_snapshot(dec.reason);
        if (dec.trigger_local_backup && g_cb)
          g_cb(dec.reason.c_str(), false);
      }
    } else if (dec.tier == crash_engine::CrashTier::CriticalDeadlock) {
      LOG_ERROR("[crash-engine] Tier 3 critical deadlock (conf=%d%%): %s "
                "[vfs=%llu ui=%llu gm=%llu big=%d live=%d ipc=%d]",
                dec.confidence, dec.reason.c_str(),
                static_cast<unsigned long long>(raw_vfs_inflight),
                static_cast<unsigned long long>(engine.shellui_stall_ms(now)),
                static_cast<unsigned long long>(engine.game_stall_ms(now)),
                big_app ? 1 : 0, sig.game_render_live ? 1 : 0,
                sig.ipc_alive ? 1 : 0);
      (void)max::daemon::klog::capture_crash_snapshot(dec.reason);
      if (dec.trigger_poweroff && g_cb) {
        g_cb(dec.reason.c_str(), true);
        break;
      }
    }
    ::usleep(1000 * 1000);
  }
  return nullptr;
}

} // namespace

void init_session_marker() noexcept {
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir("/data/MaxHEN/tmp", 0777);
  struct stat st {};
  if (::stat(kSessionMarker, &st) == 0) {
    g_unclean_shutdown.store(true, std::memory_order_release);
    LOG_WARN("[session] Previous session ended uncleanly; Save Vault preserved");
  }
  (void)atomic_write_string(kSessionMarker, "active\n");
}

void clear_session_marker() noexcept { (void)::unlink(kSessionMarker); }

bool unclean_shutdown_detected() noexcept {
  return g_unclean_shutdown.load(std::memory_order_acquire);
}

bool start(TriggerCb cb) noexcept {
  std::lock_guard<std::mutex> lock(g_mu);
  if (g_running.load(std::memory_order_acquire))
    return true;
  g_cb = cb;
  g_running.store(true, std::memory_order_release);
  if (max::daemon::pthread_create_with_stack(&g_thread, watchdog_worker,
                                             nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    return false;
  }
  g_thread_started = true;
  return true;
}

void stop() noexcept {
  pthread_t th{};
  bool should_join = false;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    g_running.store(false, std::memory_order_release);
    if (g_thread_started) {
      th = g_thread;
      g_thread_started = false;
      should_join = true;
    }
  }
  if (should_join)
    (void)pthread_join(th, nullptr);
}

void reset_shellui_heartbeat() noexcept {
  g_shellui_reset_req.store(true, std::memory_order_release);
}

void mark_shutting_down() noexcept {
  g_shutting_down.store(true, std::memory_order_release);
}

WatchdogStatus status() noexcept {
  WatchdogStatus st{};
  st.armed = g_armed.load(std::memory_order_acquire);
  st.unclean_shutdown = g_unclean_shutdown.load(std::memory_order_acquire);
  st.shellui_stall_ms = g_last_shellui_stall_ms.load(std::memory_order_acquire);
  const uint64_t cur_ms = mono_ms();
  const uint64_t st_ms = g_vfs_probe_start_ms.load(std::memory_order_acquire);
  st.vfs_inflight_ms =
      (g_vfs_probe_inflight.load(std::memory_order_acquire) &&
       st_ms > 0 && cur_ms > st_ms)
          ? (cur_ms - st_ms)
          : 0;
  return st;
}
#else
void reset_shellui_heartbeat() noexcept {}
void mark_shutting_down() noexcept {}
#endif // !MAX_HOST_TEST

} // namespace max::daemon::freeze_watchdog
