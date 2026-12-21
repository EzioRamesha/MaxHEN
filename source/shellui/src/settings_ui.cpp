/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Extracted from mono_utils.cpp for module locality.
 */

#include "hooked_funcs.hpp"
#include "ipc.hpp" // shellui_log + IPC_Client
#include "shellui_runtime.hpp"
#include "toolbox_i18n.hpp"
#include <max/log_settings.hpp>
#include <max/platform.h>
#include <max/ready.h>
#include <max/settings.hpp>

#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace {

struct OverlayLayoutCache {
  float screen_w = 0.0f;
  float screen_h = 0.0f;
  uint64_t generation = 0;
  bool initialized = false;
  max::Settings settings{};
  OverlayLayout layout{};
};

std::mutex g_overlay_mutex;
OverlayLayoutCache g_overlay_cache;

float safe_area_ratio() {
  static float cached_ratio = 1.0f;
  static auto next_read = std::chrono::steady_clock::time_point::min();
  const auto now = std::chrono::steady_clock::now();
  if (now < next_read)
    return cached_ratio;
  next_read = now + std::chrono::seconds(1);

  float ratio = 1.0f;
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (pui && mono_class_from_name) {
    MonoClass *sys_cls =
        mono_class_from_name(pui, "Sce.PlayStation.HighLevel.UI2", "UISystem");
    MonoClass *layout_cls = mono_class_from_name(
        pui, "Sce.PlayStation.HighLevel.UI2", "LayoutSettings");
    if (sys_cls && layout_cls) {
      MonoObject *settings_obj =
          Get_Property<MonoObject *>(sys_cls, nullptr, "LayoutSettings");
      if (settings_obj) {
        const float scale =
            Get_Property<float>(layout_cls, settings_obj, "SafeAreaScale");
        if (std::isfinite(scale) && scale >= 0.8f && scale <= 1.0f)
          ratio = scale;
      }
    }
  }
  cached_ratio = ratio;
  return cached_ratio;
}
} // namespace

float shellui_safe_area_ratio() { return safe_area_ratio(); }

namespace {

OverlayLayout compute_layout_for(float screen_w, float screen_h,
                                 const max::Settings &s) {
  const float safe = safe_area_ratio();
  const float inset_x = screen_w * (1.0f - safe) * 0.5f;
  const float inset_y = screen_h * (1.0f - safe) * 0.5f;
  const float usable_w = screen_w - inset_x * 2.0f;
  const float usable_h = screen_h - inset_y * 2.0f;

  max::overlay::Metrics metrics{};
  metrics.enabled = s.overlay_enabled;
  metrics.show_fps = s.overlay_fps;
  metrics.show_cpu = s.overlay_cpu;
  metrics.show_gpu = s.overlay_gpu;
  metrics.show_ram = s.overlay_ram;
  metrics.show_ip = s.overlay_ip;
  metrics.show_fan = s.overlay_fan;
  metrics.show_time = s.overlay_time;
  metrics.per_core_cpu = s.all_cpu_usage;
  metrics.font_size_pt = max::overlay_font_pt(s.overlay_font_size);
  metrics.order = s.overlay_order;
  OverlayLayout out = max::overlay::compute_overlay_layout(
      usable_w, usable_h, max::overlay::bar_edge_from_pos(s.overlay_pos),
      max::overlay::bar_align_from_value(s.overlay_align), metrics);
  out.bar_x += inset_x + static_cast<float>(s.overlay_offset_x);
  out.bar_y += inset_y + static_cast<float>(s.overlay_offset_y);
  const float min_bar_y = inset_y;
  const float max_bar_y =
      inset_y + ((usable_h > out.bar_h) ? (usable_h - out.bar_h) : 0.0f);
  if (out.bar_y < min_bar_y)
    out.bar_y = min_bar_y;
  else if (out.bar_y > max_bar_y)
    out.bar_y = max_bar_y;
  out.screen_w = screen_w;
  out.screen_h = screen_h;
  return out;
}

} // namespace

max::Settings shellui_settings(uint64_t *generation_out) {
  return max::settings_current(generation_out);
}

ShelluiOverlaySnapshot shellui_overlay_snapshot() {
  uint64_t gen = 0;
  const max::Settings live = max::settings_current(&gen);

  std::lock_guard<std::mutex> lock(g_overlay_mutex);
  const bool settings_changed =
      !g_overlay_cache.initialized || g_overlay_cache.generation != gen ||
      (gen == 0 && std::memcmp(&g_overlay_cache.settings, &live, sizeof(live)) != 0);
  if (settings_changed) {
    g_overlay_cache.settings = live;
    g_overlay_cache.generation = gen;
    g_overlay_cache.layout = compute_layout_for(
        g_overlay_cache.screen_w, g_overlay_cache.screen_h, live);
    g_overlay_cache.initialized = true;
  }
  return ShelluiOverlaySnapshot{g_overlay_cache.settings, g_overlay_cache.layout,
                                g_overlay_cache.generation};
}

void apply_overlay_layout() {
  uint64_t gen = 0;
  const max::Settings live = max::settings_current(&gen);
  std::lock_guard<std::mutex> lock(g_overlay_mutex);
  g_overlay_cache.settings = live;
  g_overlay_cache.generation = gen;
  g_overlay_cache.layout =
      compute_layout_for(g_overlay_cache.screen_w, g_overlay_cache.screen_h, live);
  g_overlay_cache.initialized = true;
}

void apply_overlay_layout(float screen_w, float screen_h) {
  uint64_t gen = 0;
  const max::Settings live = max::settings_current(&gen);
  std::lock_guard<std::mutex> lock(g_overlay_mutex);
  if (std::isfinite(screen_w) && std::isfinite(screen_h) && screen_w > 1.0f &&
      screen_h > 1.0f) {
    g_overlay_cache.screen_w = screen_w;
    g_overlay_cache.screen_h = screen_h;
  }
  g_overlay_cache.settings = live;
  g_overlay_cache.generation = gen;
  g_overlay_cache.layout =
      compute_layout_for(g_overlay_cache.screen_w, g_overlay_cache.screen_h, live);
  g_overlay_cache.initialized = true;
}

void shellui_sync_runtime_settings(const max::Settings &s) {
  toolbox_i18n::apply_system_or_ui_lang(s.ui_lang);
  (void)max::apply_log_settings(s);
}

bool load_settings() {
  max::Settings s{};
  uint64_t gen = 0;
  const bool from_shm = max::settings_shm_read(&s, &gen);
  const max_log_level effective = max::apply_log_settings(s);
  if (!from_shm) {
    LOG_WARN("settings_snapshot unavailable at ShellUI boot; using defaults");
    max::settings_set_fallback(s);
  } else {
    LOG_DEBUG("Loaded ShellUI settings from shared memory (gen=%llu)",
              static_cast<unsigned long long>(gen));
  }
  if (effective != static_cast<max_log_level>(s.log_level)) {
    LOG_WARN("ShellUI log level '%s' unavailable in this build; using '%s'",
             max_log_level_name(static_cast<max_log_level>(s.log_level)),
             max_log_level_name(effective));
  }

  toolbox_i18n::apply_system_or_ui_lang(s.ui_lang);
  max_ready_clear(MAX_FLAG_FPS_OVERLAY);
  apply_overlay_layout();
  return true;
}

bool settings_commit(const max::Settings &baseline,
                     const max::Settings &pending) {
  const auto diff = max::settings_diff_kv(baseline, pending);
  if (diff.empty()) {
    return true;
  }

  std::vector<std::pair<std::string, std::string>> pairs;
  pairs.reserve(diff.size());
  for (const auto &kv : diff) {
    pairs.emplace_back(kv.key, kv.value);
  }

  if (!IPC_Client::get_instance(false).update_settings(pairs)) {
    LOG_ERROR("Failed to commit settings update to daemon");
    return false;
  }

  const max::Settings authoritative = shellui_settings();
  apply_overlay_layout();
  shellui_sync_runtime_settings(authoritative);
  return true;
}
