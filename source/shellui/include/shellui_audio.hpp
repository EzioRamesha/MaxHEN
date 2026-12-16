#pragma once

#include <cstdint>

namespace max::shellui::audio {

inline constexpr int kSpectrumBands = 20;

struct AudioVisSnapshot {
  float bands[kSpectrumBands]{};
  uint64_t elapsed_ms = 0;
  uint64_t duration_ms = 0;
  bool playing = false;
  bool paused = false;
  int volume = 85;
  uint64_t seq = 0;
};

bool start() noexcept;
void stop() noexcept;
void set_focus_mode(bool active) noexcept;
void set_bgm_mute_locked(bool locked) noexcept;
bool is_bgm_mute_locked() noexcept;

// Lock-free seqlock read of live 20-band FFT spectrum & playback progress.
AudioVisSnapshot get_vis_snapshot() noexcept;

} // namespace max::shellui::audio
