/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) SceShellUI Remote Music audio server (:9081) and 8-channel
 * Home/Game-tile BGM mute for Music Focus Mode.
 */
#pragma once

namespace max::shellui::ps4::audio {

bool start() noexcept;
void stop() noexcept;
void set_focus_mode(bool active) noexcept;
bool is_focus_mode() noexcept;
bool is_remote_playing() noexcept;

} // namespace max::shellui::ps4::audio
