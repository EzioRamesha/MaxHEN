/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Event-driven fan-threshold maintainer on the shared kqueue reactor.
 * Disarms EVFILT_TIMER completely when fan_control is automatic (0 wakeups) and
 * arms the 2s /dev/icc_fan hold timer only while manual control is enabled.
 */

#include "daemon_housekeeping.hpp"
#include "daemon_ops.hpp"
#include "globalconf.hpp"

#include <max/log.h>
#include <max/notify.h>
#include <max/settings.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

extern "C" int sceKernelGetCpuTemperature(int *cputemp);
extern "C" int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);

namespace {

constexpr int kFanIoctl = 0xC01C8F07;
constexpr uint32_t kFanRewriteIntervalMs = 2000;

enum class FanWriteResult {
  Ok,
  OpenFailed,
  IoctlFailed,
};

FanWriteResult write_icc_fan_threshold(int temp) {
  temp = max::clamp_fan_threshold(temp);

  const int fd = open("/dev/icc_fan", O_RDONLY, 0);
  if (fd < 0)
    return FanWriteResult::OpenFailed;

  char data[10] = {};
  data[5] = static_cast<char>(temp);
  const int rc = ioctl(fd, kFanIoctl, data);
  const int ioctl_err = errno;
  close(fd);
  if (rc < 0) {
    errno = ioctl_err;
    return FanWriteResult::IoctlFailed;
  }
  return FanWriteResult::Ok;
}

struct FanMaintainer {
  max::lifecycle::KqueueReactor *reactor = nullptr;
  bool holding = false;
  bool timer_armed = false;
  bool logged_write_error = false;
  int held_threshold = -1;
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

int read_console_temp_c() {
  int soc = 0;
  if (sceKernelGetSocSensorTemperature(0, &soc) == 0 && soc > 0 && soc < 120)
    return soc;
  int cpu = 0;
  if (sceKernelGetCpuTemperature(&cpu) == 0 && cpu > 0 && cpu < 120)
    return cpu;
  return -1;
}

int compute_target_threshold(const max::Settings &cfg, int prev_threshold) {
  if (!cfg.fan_curve_enabled)
    return cfg.fan_threshold;
  const auto pts = parse_fan_curve(cfg.fan_curve.data());
  if (pts.empty())
    return cfg.fan_threshold;
  const int temp = read_console_temp_c();
  if (temp < 0)
    return cfg.fan_threshold;
  int chosen = pts.front().target_threshold;
  for (const auto &pt : pts) {
    const int enter_temp = pt.soc_temp;
    const int exit_temp = pt.soc_temp - 2; // 2C hysteresis to avoid hunting
    if (temp >= enter_temp ||
        (prev_threshold > 0 && prev_threshold <= pt.target_threshold && temp >= exit_temp)) {
      chosen = pt.target_threshold;
    }
  }
  return chosen;
}

void sync_fan_state(FanMaintainer *self) {
  if (!self || !self->reactor ||
      g_stack_shutting_down.load(std::memory_order_acquire)) {
    return;
  }

  const max::Settings cfg = g_settings.snapshot();
  if (!cfg.enable_fan_speed) {
    if (self->holding) {
      LOG_DEBUG("fan maintenance: idle (automatic; timer disarmed)");
      self->holding = false;
      self->held_threshold = -1;
      self->logged_write_error = false;
    }
    if (self->timer_armed) {
      self->reactor->cancel_timer(
          max::daemon::housekeeping::kTimerFanMaintenance);
      self->timer_armed = false;
    }
    return;
  }

  const int target_threshold = compute_target_threshold(cfg, self->held_threshold);
  if (!self->holding || self->held_threshold != target_threshold) {
    LOG_DEBUG("fan maintenance: holding threshold %d C (curve=%s)",
              target_threshold, cfg.fan_curve_enabled ? "on" : "off");
    self->holding = true;
    self->held_threshold = target_threshold;
    self->logged_write_error = false;
  }

  if (write_icc_fan_threshold(target_threshold) == FanWriteResult::Ok) {
    self->logged_write_error = false;
  } else if (!self->logged_write_error) {
    LOG_ERROR("fan maintenance: rewrite failed: %s", strerror(errno));
    self->logged_write_error = true;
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
  sync_fan_state(static_cast<FanMaintainer *>(opaque));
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
  return set_fan_threshold(max::kFanAutomaticThresholdCelsius);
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
