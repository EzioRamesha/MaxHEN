/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Remote Music Player: streams 48kHz stereo S16 PCM from browser (mobile/PC)
 * straight to PS5 libSceAudioOut in RAM — zero disk copying.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace max::daemon::remote_audio {

struct Status {
  bool ready = false;
  bool playing = false;
  bool paused = false;
  uint64_t gen = 0;
  uint64_t buffered_ms = 0;
  uint64_t played_ms = 0;
  uint64_t duration_ms = 0;
  uint64_t elapsed_ms = 0;
  uint64_t remote_cmd_seq = 0;
  int volume = 85;
  std::string title;
  std::string remote_cmd;
  std::string error;
  std::string port_info;
};

enum class RemoteCmd : uint8_t {
  None = 0,
  TogglePause,
  Next,
  Prev,
};

const char *remote_cmd_name(RemoteCmd cmd) noexcept;

void start(uint64_t gen, const std::string &title, uint64_t duration_ms = 0,
           uint64_t seek_base_ms = 0);
void pause();
void resume();
void toggle_pause();
void stop();
void seek_reset(uint64_t new_gen, uint64_t seek_base_ms = 0);
void set_volume(int vol_0_100);
void queue_remote_cmd(RemoteCmd cmd);
bool push_pcm(uint64_t gen, const uint8_t *data, size_t len_bytes);
Status status();

} // namespace max::daemon::remote_audio
