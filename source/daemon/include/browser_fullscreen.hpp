/* Copyright (C) 2026 MaxHEN
 *
 * Built-in PS5 Web Browser Fullscreen controller (wraps third_party/browser_fullscreen).
 */
#pragma once

#include <string>

namespace max::daemon {

struct BrowserFullscreenStatus {
  bool ok = false;
  bool supported = false;
  bool applied = false;
  bool in_progress = false;
  std::string engine;
  std::string message;
};

BrowserFullscreenStatus get_browser_fullscreen_status();
BrowserFullscreenStatus apply_browser_fullscreen(bool restore);
void start_boot_browser_fullscreen_if_enabled();

} // namespace max::daemon
