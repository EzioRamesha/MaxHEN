/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Obsidian Atelier Command Deck rendered at the top of the MaxHEN Toolbox
 * via <user_custom id="id_maxhen_hero_banner"/>.
 *
 * All filesystem, network, and thermal/memory telemetry queries and theme
 * writes run on a background poller thread so UserCustomElementUI.Reset,
 * OnPress, and OnRender_Hook never block the ShellUI main thread.
 */
#pragma once

#include "external_symbols.hpp"
#include <string>

namespace max::shellui::toolbox_hero {

struct AccentRgb {
  float ar, ag, ab;     // Primary accent
  float sr, sg, sb;     // Soft accent
  float card_r, card_g, card_b; // Deck base surface
  float tile_r, tile_g, tile_b, tile_a; // Telemetry tile surface
  float ink_r, ink_g, ink_b;   // Primary text ink
  float mut_r, mut_g, mut_b;   // Secondary muted text ink
  float scrim_a;               // Backdrop scrim opacity (low = vibrant art!)
  const char *default_banner;  // Built-in theme backdrop path
};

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

// Shared Obsidian Atelier palette lookup (single source of truth).
std::string normalize_accent(const std::string &accent);
AccentRgb accent_rgb(const std::string &accent);

// Non-blocking in-memory snapshot for Quick Drawer (Phase 2) & RNPS Hub (Phase 3).
// When request_fast_poll is true, grants a short 3s 1 Hz lease (auto-expires).
TelemetrySummary get_telemetry_summary(bool request_fast_poll = false);

// Non-blocking read/write of hero accent preset ("amber", "ps5", "emerald",
// "crimson", "cyan"). Disk persistence runs on the background poller thread.
std::string current_accent();
bool set_accent(const std::string &accent);

} // namespace max::shellui::toolbox_hero
