/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Obsidian Atelier Command Deck rendered at the top of the MaxHEN Toolbox
 * via <user_custom id="id_maxhen_hero_banner"/>.
 *
 * All filesystem, network, and thermal/memory telemetry queries run on a
 * background poller thread so UserCustomElementUI.Reset and OnRender_Hook
 * never block the ShellUI main thread.
 */
#pragma once

#include "external_symbols.hpp"
#include <string>

namespace max::shellui::toolbox_hero {

struct TelemetrySummary {
  bool ready = false;
  std::string fw_text = "PS5";
  std::string ip_text = "Offline";
  std::string accent = "amber";
  int cpu_temp = -1;
  int soc_temp = -1;
  int ssd_temp = -1;
  int fan_pct = -1;
  float power_w = -1.0f;
  int ram_used_mb = -1;
  int ram_total_mb = -1;
  int pt_free_pct = -1;
};

void attach_panel(const std::string &element_id, MonoObject *item);
void detach_panel();
void poll_live_update();
void shutdown();

// Thread-safe in-memory snapshot for Quick Drawer (Phase 2) & RNPS Hub (Phase 3).
// Calling this ensures the background poller is running and never blocks on I/O.
TelemetrySummary get_telemetry_summary(bool request_fast_poll = false);

// Read/write the hero accent preset ("amber", "ps5", "emerald", "crimson", "cyan")
// stored in /user/data/MaxHEN/hero_theme.cfg (atomic write via libmax_platform).
std::string current_accent();
bool set_accent(const std::string &accent);

} // namespace max::shellui::toolbox_hero
