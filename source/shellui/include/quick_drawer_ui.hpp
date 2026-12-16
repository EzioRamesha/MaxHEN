/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Phase 2: Native PUI UI2 In-Game Quick-Access Side Drawer ("Obsidian Atelier").
 *
 * Triggered anywhere (in-game or HomeUI) via L1 + R1 + Options hold.
 * Renders on Game ContainerScene RootWidget with 60fps slide-in animation,
 * GamePad input capture (no leak to running game), 4 L1/R1 tabs
 * (Live, Servers, Tools, Theme), and async worker dispatch for all
 * settings_commit / IPC actions.
 */
#pragma once

#include "shellui_types.hpp"

namespace max::shellui::quick_drawer {

bool is_open();
void open();
void close();
void toggle();

// Called from GetData_hook while drawer is open. Consumes navigation/action
// inputs and returns true when the caller should zero GamePadData.
bool consume_gamepad(const GamePadData &pad);

// Called from OnRender_Hook every frame (handles 60fps slide animation,
// 1 Hz telemetry refresh, and VR auto-hide).
void tick_on_render(bool vr_hidden);

// Clean teardown before Mono shutdown.
void teardown();

} // namespace max::shellui::quick_drawer
