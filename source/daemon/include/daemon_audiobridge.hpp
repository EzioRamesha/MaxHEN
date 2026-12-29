#pragma once

#include <cstdint>
#include <string>

namespace max::daemon::audiobridge {

struct AudioBridgeStatus {
  bool supported = false;
  bool running = false;
  int gain_pct = 100;
  int active_clients = 0;
  uint64_t frames_captured = 0;
  uint32_t session_reopens = 0;
  std::string last_error;
};

bool start(std::string *err_out = nullptr);
void stop();
void set_gain(int gain_pct);
AudioBridgeStatus status();

/** Streams live 48 kHz 16-bit stereo WAV/PCM over an accepted HTTP socket fd. */
void handle_http_stream(int fd);

} // namespace max::daemon::audiobridge
