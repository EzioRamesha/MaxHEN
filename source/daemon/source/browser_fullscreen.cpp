/* Copyright (C) 2026 MaxHEN
 *
 * Built-in PS5 Web Browser Fullscreen controller.
 */
#include "browser_fullscreen.hpp"
#include "daemon_ops.hpp"
#include "globalconf.hpp"
#include "max_thread.hpp"

#include <chrono>
#include <cstddef>
#include <mutex>
#include <thread>

#if !defined(__ORBIS__) && !defined(PS4) && !defined(MAX_HOST_TEST)
extern "C" int max_browser_fullscreen_run(int restore, char *err_buf,
                                          size_t err_cap, char *engine_buf,
                                          size_t engine_cap);
#endif

namespace max::daemon {
namespace {

std::mutex g_bf_run_mu;
std::mutex g_bf_state_mu;
BrowserFullscreenStatus g_bf_status{};

} // namespace

BrowserFullscreenStatus get_browser_fullscreen_status() {
  std::lock_guard<std::mutex> lk(g_bf_state_mu);
  BrowserFullscreenStatus st = g_bf_status;
#if defined(__ORBIS__) || defined(PS4) || defined(MAX_HOST_TEST)
  st.supported = false;
  if (st.message.empty())
    st.message = "PS5 only";
#else
  st.supported = true;
#endif
  return st;
}

BrowserFullscreenStatus apply_browser_fullscreen(bool restore) {
#if defined(__ORBIS__) || defined(PS4) || defined(MAX_HOST_TEST)
  (void)restore;
  std::lock_guard<std::mutex> st_lk(g_bf_state_mu);
  g_bf_status.ok = false;
  g_bf_status.supported = false;
  g_bf_status.in_progress = false;
  g_bf_status.message = "Browser fullscreen is only supported on PS5";
  return g_bf_status;
#else
  std::lock_guard<std::mutex> run_lk(g_bf_run_mu);
  {
    std::lock_guard<std::mutex> st_lk(g_bf_state_mu);
    g_bf_status.supported = true;
    g_bf_status.in_progress = true;
  }

  char err_buf[256]{};
  char engine_buf[32]{};
  const int rc = max_browser_fullscreen_run(restore ? 1 : 0, err_buf,
                                            sizeof(err_buf), engine_buf,
                                            sizeof(engine_buf));

  std::lock_guard<std::mutex> st_lk(g_bf_state_mu);
  g_bf_status.in_progress = false;
  if (engine_buf[0] != '\0')
    g_bf_status.engine = engine_buf;
  if (rc == 0 || rc == 2) {
    g_bf_status.ok = true;
    g_bf_status.applied = !restore;
    g_bf_status.message =
        restore ? "Browser layout restored (reopen browser)"
                : "Browser fullscreen applied (1920x1080, reopen browser)";
    if (rc == 2)
      g_bf_status.message += " (INI cache save warning)";
  } else {
    g_bf_status.ok = false;
    g_bf_status.message =
        err_buf[0] ? std::string(err_buf) : "Browser fullscreen patch failed";
  }
  return g_bf_status;
#endif
}

void start_boot_browser_fullscreen_if_enabled() {
#if !defined(__ORBIS__) && !defined(PS4) && !defined(MAX_HOST_TEST)
  if (!g_settings.snapshot().browser_fullscreen)
    return;
  (void)max::daemon::spawn_detached_with_stack([] {
    // Wait for SceShellUI startup RNPS reloads and Toolbox injection to finish
    // so NPXS40036/NPXS40003 discovery never collides with pt_syscall.
    std::this_thread::sleep_for(std::chrono::seconds(22));
    if (!g_settings.snapshot().browser_fullscreen)
      return;
    const auto st = apply_browser_fullscreen(false);
    if (!st.ok) {
      // Do not loop on boot if browser discovery fails on this firmware.
      (void)update_settings_kv({{"general.browser_fullscreen", "0"}});
    }
  });
#endif
}

} // namespace max::daemon
