#pragma once

#include <max/settings.hpp>

#include <cstddef>
#include <string_view>

namespace max::overlay {

struct MetricUi {
  int metric;
  const char *name;
  const char *title_key;
  const char *desc_key;
  const char *enable_id;
  const char *order_id;
};

inline constexpr MetricUi kMetricUi[] = {
    {max::kOverlayMetricFps, "fps", "overlay.fps", "overlay.fps.desc",
     "id_overlay_fps", "id_overlay_fps_order"},
    {max::kOverlayMetricCpu, "cpu", "overlay.cpu", "overlay.cpu.desc",
     "id_overlay_cpu", "id_overlay_cpu_order"},
    {max::kOverlayMetricGpu, "gpu", "overlay.gpu", "overlay.gpu.desc",
     "id_overlay_gpu", "id_overlay_gpu_order"},
    {max::kOverlayMetricMemory, "memory", "overlay.ram", "overlay.ram.desc",
     "id_overlay_ram", "id_overlay_ram_order"},
    {max::kOverlayMetricIp, "ip", "overlay.ip", "overlay.ip.desc",
     "id_overlay_ip", "id_overlay_ip_order"},
    {max::kOverlayMetricFan, "fan", "overlay.fan", "overlay.fan.desc",
     "id_overlay_fan", "id_overlay_fan_order"},
    {max::kOverlayMetricTime, "time", "overlay.time", "overlay.time.desc",
     "id_overlay_time", "id_overlay_time_order"},
};

inline constexpr std::size_t kMetricUiCount =
    sizeof(kMetricUi) / sizeof(kMetricUi[0]);

inline const MetricUi *metric_ui_by_metric(int metric) {
  for (const auto &row : kMetricUi) {
    if (row.metric == metric)
      return &row;
  }
  return nullptr;
}

inline const MetricUi *metric_ui_by_name(std::string_view name) {
  for (const auto &row : kMetricUi) {
    if (name == row.name)
      return &row;
  }
  return nullptr;
}

inline bool metric_toggle_on(const max::Settings &s, int metric) {
  switch (metric) {
  case max::kOverlayMetricFps:
    return s.overlay_fps;
  case max::kOverlayMetricCpu:
    return s.overlay_cpu;
  case max::kOverlayMetricGpu:
    return s.overlay_gpu;
  case max::kOverlayMetricMemory:
    return s.overlay_ram;
  case max::kOverlayMetricIp:
    return s.overlay_ip;
  case max::kOverlayMetricFan:
    return s.overlay_fan;
  case max::kOverlayMetricTime:
    return s.overlay_time;
  default:
    return false;
  }
}

} // namespace max::overlay
