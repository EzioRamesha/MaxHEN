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

void attach_panel(const std::string &element_id, MonoObject *item);
void detach_panel();
void poll_live_update();
void shutdown();

// Read/write the hero accent preset ("amber", "ps5", "emerald", "crimson", "cyan")
// stored in /user/data/MaxHEN/hero_theme.cfg (atomic write via libmax_platform).
std::string current_accent();
bool set_accent(const std::string &accent);

} // namespace max::shellui::toolbox_hero
