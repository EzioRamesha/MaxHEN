/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Event-driven fan-threshold maintainer on the shared kqueue reactor.
 * Disarms EVFILT_TIMER completely when fan_control is automatic (0 wakeups) and
 * arms the 2s /dev/icc_fan hold timer only while manual control is enabled.
 */

#include "daemon_housekeeping.hpp"
#include "daemon_ops.hpp"
#include "daemon_sys_telemetry.hpp"
#include "fan_safety.hpp"
#include "globalconf.hpp"

#include <max/log.h>
#include <max/notify.h>
#include <max/proc_query.h>
#include <max/settings.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

extern "C" int sceKernelGetCpuTemperature(int *cputemp);
extern "C" int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);

namespace {

constexpr uint32_t kFanRewriteIntervalMs = 2000;
constexpr int kMaxSocSensors = 16;

std::atomic<uint32_t> g_learned_stock_c256{0};

enum class FanWriteResult {
  Ok,
  OpenFailed,
  IoctlFailed,
};

int read_max_soc_temp() noexcept {
  int max_soc = 0;
  for (int id = 0; id < kMaxSocSensors; ++id) {
    int t = 0;
    if (sceKernelGetSocSensorTemperature(id, &t) != 0)
      break;
    if (t > 0 && t < 150 && t > max_soc)
      max_soc = t;
  }
  return max_soc;
}

FanWriteResult write_icc_fan_threshold(int temp) {
  temp = max::clamp_fan_threshold(temp);

#if defined(__ORBIS__) || defined(PS4)
  const int fd = open("/dev/icc_fan", O_RDONLY, 0);
#else
  const int fd = open("/dev/icc_fan", O_RDWR | O_CLOEXEC, 0);
#endif
  if (fd < 0)
    return FanWriteResult::OpenFailed;

  const max::daemon::fan::IccTransport transport{
      [](int dev_fd, unsigned long req, void *arg) -> int {
        return ioctl(dev_fd, req, arg);
      }};
  uint32_t stock_c256 = g_learned_stock_c256.load(std::memory_order_acquire);
  uint32_t readback_c256 = 0;
  const auto status = max::daemon::fan::write_autoservo_target(
      fd, temp, transport, &stock_c256, &readback_c256);
  if (stock_c256 != 0)
    g_learned_stock_c256.store(stock_c256, std::memory_order_release);

  switch (status) {
  case max::daemon::fan::AutoServoWriteStatus::Ok:
  case max::daemon::fan::AutoServoWriteStatus::NoopAlreadySet:
    close(fd);
    return FanWriteResult::Ok;
  case max::daemon::fan::AutoServoWriteStatus::ReadbackMismatch:
    LOG_WARN("fan: readback mismatch (wrote=%d got=%.2f)", temp,
             static_cast<double>(readback_c256) / 256.0);
    close(fd);
    errno = EIO;
    return FanWriteResult::IoctlFailed;
  case max::daemon::fan::AutoServoWriteStatus::SetFailed:
  case max::daemon::fan::AutoServoWriteStatus::ReadbackFailed: {
    const int saved_err = errno;
    close(fd);
    errno = saved_err;
    return FanWriteResult::IoctlFailed;
  }
  case max::daemon::fan::AutoServoWriteStatus::GetFailed:
    break;
  }

#if defined(__ORBIS__) || defined(PS4)
  const int ioctl_err = errno;
  close(fd);
  errno = ioctl_err;
  return FanWriteResult::IoctlFailed;
#else
  char data10[10] = {};
  data10[5] = static_cast<char>(temp);
  const int rc = ioctl(fd, max::daemon::fan::kIoctlSetAutoServo, data10);
  const int ioctl_err = errno;
  close(fd);
  if (rc < 0 || data10[0] != 0 || data10[1] != 0) {
    errno = (rc < 0) ? ioctl_err : EIO;
    return FanWriteResult::IoctlFailed;
  }
  return FanWriteResult::Ok;
#endif
}

#if defined(__ORBIS__) || defined(PS4)
struct Ps4AdaptiveFanState {
  bool initialized = false;
  float ema_temp = 0.0f;
  float prev_raw_temp = 0.0f;
  bool in_max_zone = false;
  int applied_threshold = -1;

  void reset() {
    initialized = false;
    ema_temp = 0.0f;
    prev_raw_temp = 0.0f;
    in_max_zone = false;
    applied_threshold = -1;
  }
};
#endif

struct FanMaintainer {
  max::lifecycle::KqueueReactor *reactor = nullptr;
  bool holding = false;
  bool timer_armed = false;
  bool logged_write_error = false;
  int held_threshold = -1;
  uint32_t failsafe_sweep_ticks = 0;
  pid_t last_termed_fan_pid = -1;
  max::daemon::fan::IoFailureBreaker io_breaker{};
#if defined(__ORBIS__) || defined(PS4)
  Ps4AdaptiveFanState ps4_adaptive{};
#endif
};

FanMaintainer g_fan;

void on_fan_timer(uintptr_t, void *opaque);

struct FanCurvePoint {
  int soc_temp;
  int target_threshold;
};

std::vector<FanCurvePoint> parse_fan_curve(const char *spec) {
  std::vector<FanCurvePoint> pts;
  if (!spec)
    return pts;
  const char *p = spec;
  while (*p && pts.size() < 8) {
    while (*p == ' ' || *p == ',')
      ++p;
    if (!*p)
      break;
    char *end1 = nullptr;
    long t = std::strtol(p, &end1, 10);
    if (end1 == p || *end1 != ':')
      break;
    char *end2 = nullptr;
    long th = std::strtol(end1 + 1, &end2, 10);
    if (end2 == end1 + 1)
      break;
    pts.push_back({static_cast<int>(t), max::clamp_fan_threshold(static_cast<int>(th))});
    p = end2;
  }
  std::sort(pts.begin(), pts.end(), [](const FanCurvePoint &a, const FanCurvePoint &b) {
    return a.soc_temp < b.soc_temp;
  });
  return pts;
}

[[maybe_unused]] int read_console_temp_c() {
  for (int sensor = 0; sensor < 4; ++sensor) {
    int soc = 0;
    if (sceKernelGetSocSensorTemperature(sensor, &soc) == 0 && soc > 0 &&
        soc < 120) {
      return soc;
    }
  }
  int cpu = 0;
  if (sceKernelGetCpuTemperature(&cpu) == 0 && cpu > 0 && cpu < 120)
    return cpu;
  return -1;
}

#if defined(__ORBIS__) || defined(PS4)
int compute_ps4_adaptive_threshold(const max::Settings &cfg,
                                   Ps4AdaptiveFanState &st) {
  const int target = max::clamp_fan_threshold(cfg.fan_threshold);
  const int raw = read_console_temp_c();
  if (raw < 0)
    return target;

  const float raw_f = static_cast<float>(raw);
  if (!st.initialized) {
    st.initialized = true;
    st.ema_temp = raw_f;
    st.prev_raw_temp = raw_f;
    st.in_max_zone = (raw >= target);
    st.applied_threshold = std::min(79, target + 8);
  } else {
    st.ema_temp = 0.70f * st.ema_temp + 0.30f * raw_f;
  }

  const float dt = raw_f - st.prev_raw_temp;
  st.prev_raw_temp = raw_f;

  // Hysteresis for Max zone: enter at target, exit only 2C below target.
  if (st.ema_temp >= static_cast<float>(target) || raw >= target + 1) {
    st.in_max_zone = true;
  } else if (st.ema_temp <= static_cast<float>(target - 2)) {
    st.in_max_zone = false;
  }

  const int stock_max = 79;
  const float delta = static_cast<float>(target) - st.ema_temp;
  int desired = target;
  bool emergency = false;

  if (raw >= target + 4) {
    // Thermal runaway safety override: immediate full cooling.
    desired = max::clamp_fan_threshold(target - 2);
    emergency = true;
  } else if (st.in_max_zone) {
    // At or above target temp -> max cooling at exact user target.
    desired = target;
  } else if (delta <= 3.0f) {
    // Fast zone (T-3C .. T): smooth ramp T+1 .. T+4 + predictive dT lead.
    const float t = std::clamp(delta / 3.0f, 0.0f, 1.0f);
    desired = target + static_cast<int>(std::lround(1.0f + t * 3.0f));
    if (dt >= 1.0f)
      desired -= 1;
  } else if (delta <= 8.0f) {
    // Medium zone (T-8C .. T-3C): smooth ramp T+5 .. T+12 + predictive dT lead.
    const float t = std::clamp((delta - 3.0f) / 5.0f, 0.0f, 1.0f);
    desired = target + static_cast<int>(std::lround(5.0f + t * 7.0f));
    if (dt >= 1.5f)
      desired -= 1;
  } else {
    // Slow / silent zone (below T-8C): quiet normal airflow.
    desired = target + 14;
  }

  desired = std::min(stock_max, max::clamp_fan_threshold(desired));

  // Acoustic slew-rate limiter: smooth transitions with no jet-engine pulsing.
  if (!emergency && st.applied_threshold > 0) {
    if (desired < st.applied_threshold - 2) {
      desired = st.applied_threshold - 2; // Ramp up max 2C per 2s tick
    } else if (desired > st.applied_threshold + 1) {
      desired = st.applied_threshold + 1; // Relax down max 1C per 2s tick
    }
  }

  st.applied_threshold = desired;
  return desired;
}
#endif

std::atomic<uint64_t> g_selftest_until_ms{0};
std::atomic<bool> g_guard_active{false};
std::atomic<bool> g_night_active{false};
max::daemon::fan::ThermalGuardState g_guard_state{};

uint64_t fan_mono_ms() noexcept {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

bool is_night_hours() noexcept {
  const std::time_t now = std::time(nullptr);
  struct tm tm_now {};
  if (!::localtime_r(&now, &tm_now))
    return false;
  return tm_now.tm_hour >= 23 || tm_now.tm_hour < 7;
}

int compute_target_threshold(const max::Settings &cfg, FanMaintainer *self) {
  int cpu_c = 0;
  (void)sceKernelGetCpuTemperature(&cpu_c);
  const int soc_c = read_max_soc_temp();
  const int live_temp = std::max(cpu_c, soc_c);
  max::daemon::telemetry::record_thermal_sample("", cpu_c, soc_c);

  const uint64_t now_ms = fan_mono_ms();
  const uint64_t st_until = g_selftest_until_ms.load(std::memory_order_acquire);
  if (st_until > now_ms) {
    g_night_active.store(false, std::memory_order_release);
    return max::clamp_fan_threshold(max::daemon::fan::kEmergencyTargetCelsius);
  }
  if (st_until != 0)
    g_selftest_until_ms.store(0, std::memory_order_release);

  // Over-temperature safety guard:
  //  - >= 88 C triggers emergency cooling immediately (0-tick delay)
  //  - >= 85 C triggers after 3 consecutive ticks (6 s)
  //  - < 78 C clears emergency cooling
  const bool was_guard = g_guard_state.active;
  const bool is_guard = g_guard_state.update(live_temp);
  g_guard_active.store(is_guard, std::memory_order_release);
  if (!was_guard && is_guard) {
    LOG_WARN("[fan-guard] high temp %d C; forcing emergency cooling (%d C)",
             live_temp, max::daemon::fan::kEmergencyTargetCelsius);
  } else if (was_guard && !is_guard) {
    LOG_INFO("[fan-guard] temp recovered (%d C); resuming configured curve",
             live_temp);
  }
  if (is_guard) {
    g_night_active.store(false, std::memory_order_release);
    return max::clamp_fan_threshold(max::daemon::fan::kEmergencyTargetCelsius);
  }

  const int prev_threshold = self ? self->held_threshold : -1;
  int chosen = cfg.fan_threshold;
  if (!cfg.fan_curve_enabled) {
#if defined(__ORBIS__) || defined(PS4)
    if (self)
      chosen = compute_ps4_adaptive_threshold(cfg, self->ps4_adaptive);
#endif
  } else {
    const auto pts = parse_fan_curve(cfg.fan_curve.data());
    if (pts.empty()) {
#if defined(__ORBIS__) || defined(PS4)
      if (self)
        chosen = compute_ps4_adaptive_threshold(cfg, self->ps4_adaptive);
#endif
    } else if (live_temp > 0) {
      chosen = pts.front().target_threshold;
      for (const auto &pt : pts) {
        const int enter_temp = pt.soc_temp;
        const int exit_temp = pt.soc_temp - 2; // 2C hysteresis to avoid hunting
        if (live_temp >= enter_temp ||
            (prev_threshold > 0 && prev_threshold <= pt.target_threshold &&
             live_temp >= exit_temp)) {
          chosen = pt.target_threshold;
        }
      }
    }
  }

  const bool night_ok =
      cfg.fan_night_mode && is_night_hours() && live_temp > 0 && live_temp < 76;
  g_night_active.store(night_ok, std::memory_order_release);
  if (night_ok) {
    chosen = std::min(78, max::clamp_fan_threshold(chosen + 4));
  }
  return chosen;
}

void stop_failsafe_fan_payloads(FanMaintainer *self) {
  static constexpr const char *kFailsafeFanNames[] = {
      "fan_target.elf",
      "fan_target",
  };
  const pid_t my_pid = getpid();
  pid_t still_alive_pid = -1;
  for (const char *name : kFailsafeFanNames) {
    const pid_t pid = max_find_pid(name);
    if (pid <= 1 || pid == my_pid)
      continue;
    const int sig = (pid == self->last_termed_fan_pid) ? SIGKILL : SIGTERM;
    if (kill(pid, sig) == 0) {
      LOG_INFO("fan maintenance: stopped fail-safe fan payload %s (pid=%d, sig=%d); MaxHEN taking over",
               name, static_cast<int>(pid), sig);
      still_alive_pid = (sig == SIGTERM) ? pid : -1;
    }
    break;
  }
  self->last_termed_fan_pid = still_alive_pid;
}

void sync_fan_state(FanMaintainer *self) {
  if (!self || !self->reactor ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }

  const max::Settings cfg = g_settings.snapshot();
  if (!cfg.enable_fan_speed) {
    if (self->holding) {
      LOG_DEBUG("fan maintenance: idle (automatic; restoring stock target)");
      (void)restore_automatic_fan();
      self->holding = false;
      self->held_threshold = -1;
      self->logged_write_error = false;
      self->failsafe_sweep_ticks = 0;
      self->last_termed_fan_pid = -1;
      self->io_breaker.reset();
#if defined(__ORBIS__) || defined(PS4)
      self->ps4_adaptive.reset();
#endif
    }
    if (self->timer_armed) {
      self->reactor->cancel_timer(
          max::daemon::housekeeping::kTimerFanMaintenance);
      self->timer_armed = false;
    }
    return;
  }

  if (self->io_breaker.tripped) {
    return;
  }

  // Sweep standalone fail-safe fan payloads (e.g. fan_target.elf) immediately
  // on enable and every 10s (5 x 2s ticks) so payloads autoloaded after MaxHEN
  // are cleanly handed off once MaxHEN's fan controller is active.
  if (!self->holding || self->failsafe_sweep_ticks == 0 ||
      self->last_termed_fan_pid > 0) {
    stop_failsafe_fan_payloads(self);
    self->failsafe_sweep_ticks = 5;
  } else {
    --self->failsafe_sweep_ticks;
  }

  const int target_threshold = compute_target_threshold(cfg, self);
  if (!self->holding || self->held_threshold != target_threshold) {
    LOG_DEBUG("fan maintenance: holding threshold %d C (curve=%s)",
              target_threshold, cfg.fan_curve_enabled ? "on" : "off");
    self->holding = true;
    self->held_threshold = target_threshold;
    self->logged_write_error = false;
  }

  if (write_icc_fan_threshold(target_threshold) == FanWriteResult::Ok) {
    self->logged_write_error = false;
    self->io_breaker.record_success();
  } else {
    if (!self->logged_write_error) {
      LOG_ERROR("fan maintenance: rewrite failed: %s", strerror(errno));
      self->logged_write_error = true;
    }
    if (self->io_breaker.record_failure()) {
      LOG_ERROR("fan maintenance: %d consecutive I/O failures; handing fan "
                "back to stock controller",
                max::daemon::fan::kMaxConsecutiveIoFailures);
      if (self->timer_armed) {
        self->reactor->cancel_timer(
            max::daemon::housekeeping::kTimerFanMaintenance);
        self->timer_armed = false;
      }
      return;
    }
  }

  if (!self->timer_armed) {
    if (self->reactor->set_periodic_timer(
            max::daemon::housekeeping::kTimerFanMaintenance,
            kFanRewriteIntervalMs, on_fan_timer, self)) {
      self->timer_armed = true;
    }
  }
}

void on_fan_timer(uintptr_t, void *opaque) {
  sync_fan_state(static_cast<FanMaintainer *>(opaque));
}

void on_fan_config_changed_task(void *opaque) {
  auto *self = static_cast<FanMaintainer *>(opaque);
  if (self)
    self->io_breaker.reset();
  sync_fan_state(self);
}

} // namespace

bool set_fan_threshold(int temp) {
  switch (write_icc_fan_threshold(temp)) {
  case FanWriteResult::Ok:
    return true;
  case FanWriteResult::OpenFailed:
    LOG_ERROR("fan: open /dev/icc_fan failed: %s", strerror(errno));
    max_notify(true, "notify.fan.open_failed");
    return false;
  case FanWriteResult::IoctlFailed:
    LOG_ERROR("fan: ioctl failed: %s", strerror(errno));
    max_notify(true, "notify.fan.set_failed");
    return false;
  }
  return false;
}

bool restore_automatic_fan() {
  const uint32_t learned =
      g_learned_stock_c256.load(std::memory_order_acquire);
  const int stock_c =
      max::daemon::fan::is_valid_stock_c256(learned)
          ? static_cast<int>(learned / 256u)
          : max::kFanAutomaticThresholdCelsius;
  return set_fan_threshold(stock_c);
}

void fan_maintenance_attach(max::lifecycle::KqueueReactor &reactor) noexcept {
  g_fan = {};
  g_fan.reactor = &reactor;
  LOG_INFO("fan maintenance attached (event-driven kqueue timer)");
  (void)reactor.post(on_fan_config_changed_task, &g_fan);
}

void fan_maintenance_detach(max::lifecycle::KqueueReactor &reactor) noexcept {
  reactor.cancel_timer(max::daemon::housekeeping::kTimerFanMaintenance);
  if (__atomic_load_n(&g_fan.reactor, __ATOMIC_ACQUIRE) == &reactor) {
    __atomic_store_n(&g_fan.reactor,
                     static_cast<max::lifecycle::KqueueReactor *>(nullptr),
                     __ATOMIC_RELEASE);
    g_fan.timer_armed = false;
  }
}

void fan_maintenance_notify_config_changed() noexcept {
  auto *reactor = __atomic_load_n(&g_fan.reactor, __ATOMIC_ACQUIRE);
  if (reactor && reactor->is_running()) {
    (void)reactor->post(on_fan_config_changed_task, &g_fan);
  }
}

void read_console_temps(int &cpu_c, int &soc_c) noexcept {
  cpu_c = 0;
  (void)sceKernelGetCpuTemperature(&cpu_c);
  soc_c = read_max_soc_temp();
}

int read_console_fan_pct() noexcept {
#if defined(__ORBIS__) || defined(PS4) || defined(MAX_HOST_TEST)
  return 0;
#else
#if defined(__ORBIS__) || defined(PS4)
  const int fd = open("/dev/icc_fan", O_RDONLY, 0);
#else
  const int fd = open("/dev/icc_fan", O_RDWR | O_CLOEXEC, 0);
#endif
  if (fd < 0)
    return 0;
  uint8_t ext[max::daemon::fan::kExtStateBufSize] = {};
  int pct = 0;
  if (ioctl(fd, max::daemon::fan::kIoctlGetExtState, ext) == 0) {
    pct = max::daemon::fan::decode_ext_fan_pct(ext);
  }
  close(fd);
  return pct;
#endif
}

void start_fan_selftest() noexcept {
  g_selftest_until_ms.store(fan_mono_ms() + 4000ull, std::memory_order_release);
  fan_maintenance_notify_config_changed();
}

bool fan_guard_active() noexcept {
  return g_guard_active.load(std::memory_order_acquire);
}

bool fan_night_active() noexcept {
  return g_night_active.load(std::memory_order_acquire);
}

bool fan_selftest_active() noexcept {
  const uint64_t until = g_selftest_until_ms.load(std::memory_order_acquire);
  return until > 0 && until > fan_mono_ms();
}
