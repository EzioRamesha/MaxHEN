#pragma once

namespace max::shellui::audio {

bool start() noexcept;
void stop() noexcept;
void set_focus_mode(bool active) noexcept;
void set_bgm_mute_locked(bool locked) noexcept;
bool is_bgm_mute_locked() noexcept;

} // namespace max::shellui::audio
