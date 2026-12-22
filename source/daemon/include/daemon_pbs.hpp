/* Copyright (C) 2026 MaxHEN
 *
 * Built-in PBS-Payload live H.264 + 48kHz PCM broadcast stream controller.
 */
#pragma once

#include <string>

namespace max::daemon::pbs {

struct PbsStatus {
  bool running = false;
  bool active = false;
  int port = 0;
  std::string profile = "1080p";
  std::string last_error;
};

bool start(const std::string &profile = "1080p",
           std::string *err_out = nullptr) noexcept;
void stop() noexcept;
bool set_profile(const std::string &profile,
                 std::string *err_out = nullptr) noexcept;
PbsStatus status() noexcept;

} // namespace max::daemon::pbs
