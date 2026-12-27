/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Shared value providers for toolbox UI binding (XML path + optional hooks).
 */
#include "toolbox_values.hpp"
#include "toolbox_hero_ui.hpp"

#include "hooked_funcs.hpp"
#include "external_symbols.hpp"
#include "shellui_audio.hpp"
#include "shellui_payload_state.hpp"
#include "shellui_state.hpp"
#include "toolbox_i18n.hpp"
#include "dynamic_ui_runtime.hpp"
#include "plugin_sprx_pages.hpp"

#include <max/platform.h>
#include <max/ipc_client.hpp>

#include <algorithm>
#include <cstring>
#include <ranges>
#include <string>

namespace {

std::string bool_str(bool v) { return v ? "1" : "0"; }
std::string int_str(int v) { return std::to_string(v); }

struct ExactValueEntry {
  const char *id;
  std::string (*get)();
};

const ExactValueEntry kExactValues[] = {
    {"id_lm_test", +[]() -> std::string { return "0"; }},
    {"id_start_opt",
     +[]() -> std::string {
       return int_str(shellui_settings().startup_open_after_load);
     }},
    {"id_overlay_enabled",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_enabled); }},
    {"id_overlay_background",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_background); }},
    {"id_overlay_gpu",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_gpu); }},
    {"id_overlay_fps",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_fps); }},
    {"id_overlay_ip",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_ip); }},
    {"id_overlay_fan",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_fan); }},
    {"id_overlay_time",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_time); }},
    {"id_all_cpu_usage",
     +[]() -> std::string { return bool_str(shellui_settings().all_cpu_usage); }},
    {"id_overlay_cpu",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_cpu); }},
    {"id_overlay_ram",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_ram); }},
    {"id_disp_titleids",
     +[]() -> std::string { return bool_str(shellui_settings().display_tids); }},
    {"id_browser_fullscreen",
     +[]() -> std::string { return bool_str(shellui_settings().browser_fullscreen); }},
    {"id_enable_fan_speed",
     +[]() -> std::string { return bool_str(shellui_settings().enable_fan_speed); }},
    {"id_fan_curve_enabled",
     +[]() -> std::string { return bool_str(shellui_settings().fan_curve_enabled); }},
    {"id_quick_menu_shortcut",
     +[]() -> std::string { return int_str(shellui_settings().quick_menu_shortcut_opt); }},
    {"id_hero_theme_accent",
     +[]() -> std::string { return max::shellui::toolbox_hero::current_accent(); }},
    {"id_rest_1",
     +[]() -> std::string {
       return int_str(static_cast<int>(shellui_settings().rest_mode_delay_seconds));
     }},
    {"id_fan_speed",
     +[]() -> std::string { return int_str(shellui_settings().fan_threshold); }},
    {"id_cheats_shortcut",
     +[]() -> std::string { return int_str(shellui_settings().cheats_shortcut_opt); }},
    {"id_cheats_mirror",
     +[]() -> std::string { return int_str(shellui_settings().cheats_mirror); }},
    {"id_ui_lang", +[]() -> std::string { return int_str(shellui_settings().ui_lang); }},
    {"id_log_level",
     +[]() -> std::string {
       const int effective =
           shellui_settings().log_level > MAX_LOG_COMPILE_LEVEL
               ? static_cast<int>(MAX_LOG_COMPILE_LEVEL)
               : shellui_settings().log_level;
       return int_str(effective);
     }},
    {"id_log_max_bytes",
     +[]() -> std::string {
       return int_str(max::clamp_log_max_bytes(shellui_settings().log_max_bytes));
     }},
    {"id_debug_jb",
     +[]() -> std::string { return bool_str(shellui_settings().debug_app_jb_msg); }},
    {"id_app_jailbreak_enabled",
     +[]() -> std::string {
       return bool_str(shellui_settings().app_jailbreak_enabled);
     }},
    {"id_custom_game_opts",
     +[]() -> std::string { return bool_str(shellui_settings().maxhen_game_opts); }},
    {"id_unlock_hfr_vrr",
     +[]() -> std::string { return bool_str(shellui_settings().unlock_hfr_vrr); }},
    {"id_force_120hz",
     +[]() -> std::string { return bool_str(shellui_settings().force_120hz); }},
    {"id_usbc_dp",
     +[]() -> std::string { return bool_str(shellui_settings().usbc_dp_enabled); }},
    {"id_direct_eth",
     +[]() -> std::string { return bool_str(shellui_settings().direct_eth_enabled); }},
    {"id_overlay_change_pos",
     +[]() -> std::string { return int_str(shellui_settings().overlay_pos); }},
    {"id_overlay_align",
     +[]() -> std::string { return int_str(shellui_settings().overlay_align); }},
    {"id_overlay_offset_x",
     +[]() -> std::string { return int_str(shellui_settings().overlay_offset_x); }},
    {"id_overlay_offset_y",
     +[]() -> std::string { return int_str(shellui_settings().overlay_offset_y); }},
    {"id_overlay_font_size",
     +[]() -> std::string { return int_str(shellui_settings().overlay_font_size); }},
    {"id_overlay_fahrenheit",
     +[]() -> std::string { return bool_str(shellui_settings().overlay_fahrenheit); }},
    {"id_overlay_label_color",
     +[]() -> std::string {
       const auto &s = shellui_settings();
       if (s.overlay_label_r == 0 && s.overlay_label_g == 220) return "1";
       if (s.overlay_label_r == 60 && s.overlay_label_g == 230) return "2";
       if (s.overlay_label_r == 255 && s.overlay_label_g == 220) return "3";
       if (s.overlay_label_r == 255 && s.overlay_label_g == 60) return "4";
       if (s.overlay_label_r == 255 && s.overlay_label_g == 145) return "5";
       if (s.overlay_label_r == 70 && s.overlay_label_g == 140) return "6";
       if (s.overlay_label_r == 255 && s.overlay_label_g == 255) return "7";
       return "0";
     }},
    {"id_overlay_value_color",
     +[]() -> std::string {
       const auto &s = shellui_settings();
       if (s.overlay_value_r == 0 && s.overlay_value_g == 220) return "1";
       if (s.overlay_value_r == 60 && s.overlay_value_g == 230) return "2";
       if (s.overlay_value_r == 255 && s.overlay_value_g == 220) return "3";
       if (s.overlay_value_r == 255 && s.overlay_value_g == 0) return "4";
       if (s.overlay_value_r == 255 && s.overlay_value_g == 145) return "5";
       return "0";
     }},
    {"id_overlay_bg_color",
     +[]() -> std::string {
       const auto &s = shellui_settings();
       if (s.overlay_bg_b == 48) return "1";
       if (s.overlay_bg_r == 32 && s.overlay_bg_b == 48) return "2";
       if (s.overlay_bg_r == 36 && s.overlay_bg_g == 36) return "3";
       return "0";
     }},
    {"id_overlay_bg_alpha",
     +[]() -> std::string { return int_str(shellui_settings().overlay_bg_a); }},
    {"id_svc_ftpsrv",
     +[]() -> std::string { return bool_str(shellui_settings().svc_ftpsrv); }},
    {"id_svc_klogsrv",
     +[]() -> std::string { return bool_str(shellui_settings().klog_server_enabled); }},
    {"id_svc_binsrv",
     +[]() -> std::string { return bool_str(shellui_settings().svc_binsrv); }},
    {"id_svc_shsrv",
     +[]() -> std::string { return bool_str(shellui_settings().svc_shsrv); }},
    {"id_svc_gdbsrv",
     +[]() -> std::string { return bool_str(shellui_settings().svc_gdbsrv); }},
    {"id_svc_rpcsrv",
     +[]() -> std::string { return bool_str(shellui_settings().svc_rpcsrv); }},
    {"id_music_focus_bgm_mute",
     +[]() -> std::string {
       return bool_str(max::shellui::audio::is_bgm_mute_locked());
     }},
    {"id_music_focus_volume",
     +[]() -> std::string {
       const int v = max::shellui::audio::get_vis_snapshot().volume;
       const int snapped = ((v + 10) / 20) * 20;
       return int_str(snapped < 20 ? 20 : (snapped > 100 ? 100 : snapped));
     }},
    {"id_overlay_fps_order",
     +[]() -> std::string {
       return int_str(
           max::overlay_metric_position(shellui_settings().overlay_order,
                                          max::kOverlayMetricFps));
     }},
    {"id_overlay_cpu_order",
     +[]() -> std::string {
       return int_str(
           max::overlay_metric_position(shellui_settings().overlay_order,
                                          max::kOverlayMetricCpu));
     }},
    {"id_overlay_gpu_order",
     +[]() -> std::string {
       return int_str(
           max::overlay_metric_position(shellui_settings().overlay_order,
                                          max::kOverlayMetricGpu));
     }},
    {"id_overlay_ram_order",
     +[]() -> std::string {
       return int_str(max::overlay_metric_position(
           shellui_settings().overlay_order, max::kOverlayMetricMemory));
     }},
    {"id_overlay_ip_order",
     +[]() -> std::string {
       return int_str(
           max::overlay_metric_position(shellui_settings().overlay_order,
                                          max::kOverlayMetricIp));
     }},
    {"id_overlay_fan_order",
     +[]() -> std::string {
       return int_str(
           max::overlay_metric_position(shellui_settings().overlay_order,
                                          max::kOverlayMetricFan));
     }},
    {"id_overlay_time_order",
     +[]() -> std::string {
       return int_str(
           max::overlay_metric_position(shellui_settings().overlay_order,
                                          max::kOverlayMetricTime));
     }},
    /* Exact list id only — not id_toolbox_shortcut_N list_items. */
    {"id_toolbox_shortcut",
     +[]() -> std::string { return int_str(shellui_settings().toolbox_shortcut_opt); }},
};

bool try_exact_value(const std::string &id, std::string &out) {
  for (const auto &e : kExactValues) {
    if (id == e.id) {
      out = e.get();
      return true;
    }
  }
  return false;
}

bool try_payload_control_value(const std::string &id, std::string &out) {
  constexpr std::string_view kRunPrefix = "id_payload_run_";
  constexpr std::string_view kAutoStartPrefix = "id_payload_autostart_";
  constexpr std::string_view kPriorityPrefix = "id_payload_priority_";
  constexpr std::string_view kDelayPrefix = "id_payload_delay_";
  std::string_view payload_id;
  bool is_run = false;
  bool is_priority = false;
  bool is_delay = false;
  if (id.starts_with(kRunPrefix)) {
    payload_id = std::string_view(id).substr(kRunPrefix.size());
    is_run = true;
  } else if (id.starts_with(kAutoStartPrefix)) {
    payload_id = std::string_view(id).substr(kAutoStartPrefix.size());
  } else if (id.starts_with(kPriorityPrefix)) {
    payload_id = std::string_view(id).substr(kPriorityPrefix.size());
    is_priority = true;
  } else if (id.starts_with(kDelayPrefix)) {
    payload_id = std::string_view(id).substr(kDelayPrefix.size());
    is_delay = true;
  } else {
    return false;
  }
  for (const auto &entry : g_ui.payloads_list) {
    if (entry.id != payload_id)
      continue;
    if (is_priority || is_delay) {
      MaxPayloadConfig config;
      max_payload_config_load(entry.shellui_path.c_str(), &config);
      out = int_str(is_priority ? config.priority : config.delay_seconds);
      return true;
    }
    out = bool_str(is_run
                       ? shellui_payload_resolve_recorded_pid(entry.tid.c_str(),
                                                              nullptr, 0) > 1
                       : if_exists((entry.shellui_path + ".auto_start").c_str()));
    return true;
  }
  return false;
}

bool try_cheat_value(const std::string &id, std::string &out) {
  bool enabled = false;
  if (!g_ui.cheat_toggle_value(id, &enabled))
    return false;
  out = bool_str(enabled);
  return true;
}

bool try_patch_value(const std::string &id, std::string &out) {
  bool enabled = false;
  if (!g_ui.patch_toggle_value(id, &enabled))
    return false;
  out = bool_str(enabled);
  return true;
}

bool try_external_plugin_value(const std::string &id, std::string &out) {
  using max::shellui::plugin_pages::kPluginAutoStartPrefix;
  using max::shellui::plugin_pages::kPluginRunPrefix;
  using max::shellui::plugin_pages::split_control_id;

  std::string plugin_id;
  bool is_run = false;
  if (split_control_id(id, kPluginRunPrefix, plugin_id, 9, 9)) {
    is_run = true;
  } else if (!split_control_id(id, kPluginAutoStartPrefix, plugin_id, 9, 9)) {
    return false;
  }
  const auto it = std::ranges::find(g_ui.external_plugins, plugin_id,
                                    &PluginInventoryItem::plugin_id);
  if (it == g_ui.external_plugins.end())
    return false;
  out = bool_str(is_run ? it->running : it->auto_start);
  return true;
}

bool try_external_sprx_value(const std::string &id, std::string &out) {
  using max::shellui::plugin_pages::kSprxAutoStartPrefix;
  using max::shellui::plugin_pages::kSprxEnabledPrefix;
  using max::shellui::plugin_pages::split_control_id;

  std::string sprx_id;
  bool is_enabled = false;
  if (split_control_id(id, kSprxEnabledPrefix, sprx_id, 1, 31)) {
    is_enabled = true;
  } else if (!split_control_id(id, kSprxAutoStartPrefix, sprx_id, 1, 31)) {
    return false;
  }
  const auto it =
      std::ranges::find(g_ui.external_sprx, sprx_id, &SprxInventoryItem::id);
  if (it == g_ui.external_sprx.end())
    return false;
  out = bool_str(is_enabled ? it->enabled : it->auto_start);
  return true;
}

bool try_dynamic_control_value(const std::string &id, std::string &out) {
  return max::shellui::dynamic_ui::resolve_control_value(id, out);
}

} // namespace

std::string resolve_toolbox_control_value(const std::string &id) {
  std::string value;

  if (try_payload_control_value(id, value))
    return value;
  if (try_exact_value(id, value))
    return value;
  if (try_cheat_value(id, value))
    return value;
  if (try_patch_value(id, value))
    return value;
  if (try_external_plugin_value(id, value))
    return value;
  if (try_external_sprx_value(id, value))
    return value;
  if (try_dynamic_control_value(id, value))
    return value;

  return {};
}
