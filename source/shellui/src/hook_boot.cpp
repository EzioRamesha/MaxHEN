/* Copyright (C) 2025 MaxHEN / LightningMods
 * Extracted from hook_functions.cpp — hook_boot
 */
#include "hooked_funcs.hpp"
#include "quick_drawer_ui.hpp"
#include "debug_settings_route_runtime.hpp"
#include "detour.h"
#include "folders.hpp"
#include "ipc.hpp"
#include <max/proc_query.h>
#include <max/notify.h>
#include <msg.hpp>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fstream>
#include <unistd.h>
#include <vector>
#include <atomic>
#include <cstring>
#include <memory>

#include "shellui_state.hpp"
#include "startup_guard.hpp"
#include <max/platform.h>

std::string Mono_to_String(MonoString *str);

static constexpr const char kHomeTopNavUri[] = "MaxHEN?NavUI=1";
static constexpr const char kHomeTopNavPaddedUri[] = "MaxHEN?NavUI=001";
static constexpr const char kLegacyHomeTopNavUri[] = "MaxHEN?NavUI";

static void post_local_game_action(const std::string &path,
                                   const std::string &body,
                                   const char *ok_msg) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return;
  struct sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(9080);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) ==
      0) {
    const std::string req =
        "POST " + path +
        " HTTP/1.1\r\nHost: 127.0.0.1:9080\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    size_t off = 0;
    while (off < req.size()) {
      const ssize_t n = ::send(fd, req.data() + off, req.size() - off, 0);
      if (n <= 0)
        break;
      off += static_cast<size_t>(n);
    }
    char rbuf[256];
    (void)::recv(fd, rbuf, sizeof(rbuf), 0);
    max_notify(1, "%s", ok_msg);
  } else {
    max_notify(1, "Action failed (daemon offline)");
  }
  ::close(fd);
}

static void *backup_save_worker(void *arg) {
  std::unique_ptr<std::string> tid(static_cast<std::string *>(arg));
  if (!tid || tid->empty())
    return nullptr;
  post_local_game_action("/api/fs/backup_saves",
                         "{\"tid\":\"" + *tid +
                             "\",\"dest\":\"/data/MaxHEN/backups/savedata\"}",
                         ("Save backup started: " + *tid).c_str());
  return nullptr;
}

static void *dump_game_worker(void *arg) {
  std::unique_ptr<std::string> tid(static_cast<std::string *>(arg));
  if (!tid || tid->empty())
    return nullptr;
  post_local_game_action("/api/games/dump", "{\"tid\":\"" + *tid + "\"}",
                         ("Game dump started: " + *tid).c_str());
  return nullptr;
}

static bool is_home_top_nav_uri(const std::string &uri) {
  return uri == kHomeTopNavUri || uri == kHomeTopNavPaddedUri ||
         uri == kLegacyHomeTopNavUri;
}

bool handle_uri_boot_common(MonoString* uri, int opt, MonoString* titleIdForBootAction) {
    std::string uri_string = Mono_to_String(uri);
    std::string titleId = titleIdForBootAction ? Mono_to_String(titleIdForBootAction) : "";
    
    LOG_DEBUG("Boot: %s (%s), OPT %i", 
                uri_string.c_str(), 
                !titleId.empty() ? titleId.c_str() : "NULL", 
                opt);
  
    if(uri_string == "MaxHEN?Cheats") {
      LOG_DEBUG("cheats_shortcut URI detected");
      g_ui.cheats_shortcut_activated = true;
      return true; // Signal to redirect
    }
    else if(uri_string == "MaxHEN?Cheats_not_open") {
      LOG_DEBUG("cheats_shortcut (not open) URI detected");
      g_ui.cheats_shortcut_activated_not_open = true;
      return true;
    }
    else if(uri_string == "MaxHEN?Patches_not_open") {
      LOG_DEBUG("patches_shortcut (not open) URI detected");
      g_ui.patches_shortcut_activated_not_open = true;
      return true;
    }
    else if (uri_string == "MaxHEN?DL_UPDATE") {
        LOG_DEBUG("DL_UPDATE URI detected");
        
        return true; // Signal to redirect
    }
    else if (uri_string == "MaxHEN?QuickMenu") {
      LOG_DEBUG("quick_menu_shortcut URI detected");
      g_ui.quick_menu_shortcut_activated = true;
      return true;
    }
    else if (is_home_top_nav_uri(uri_string)) {
      LOG_DEBUG("HomeUI top-nav MaxHEN URI detected");
      return true;
    }
    else if (uri_string == "MaxHEN?CloseGame") {
      max_bigapp_process_t proc{};
      if (max_resolve_running_bigapp(&proc) == 0 && proc.pid > 1)
        IPC_Client::get_instance(false).force_kill_pid(proc.pid);
      return false;
    }
    else if (uri_string.rfind("MaxHEN?BackupSave&titleid=", 0) == 0) {
      const std::string tid = uri_string.substr(26);
      if (!tid.empty()) {
        pthread_t th{};
        auto *arg = new std::string(tid);
        if (pthread_create(&th, nullptr, backup_save_worker, arg) == 0)
          pthread_detach(th);
        else
          delete arg;
      }
      return false;
    }
    else if (uri_string.rfind("MaxHEN?DumpGame&titleid=", 0) == 0) {
      const std::string tid = uri_string.substr(24);
      if (!tid.empty()) {
        pthread_t th{};
        auto *arg = new std::string(tid);
        if (pthread_create(&th, nullptr, dump_game_worker, arg) == 0)
          pthread_detach(th);
        else
          delete arg;
      }
      return false;
    }
    else {
  const auto fu = max::shellui::folders::handle_folder_uri(uri_string);
  if (fu != max::shellui::folders::FolderUri::NotOurs)
    LOG_INFO("[Folders] Boot URI '%s' -> %d", uri_string.c_str(),
             static_cast<int>(fu));
  if (fu == max::shellui::folders::FolderUri::OpenPick) {
        g_ui.folder_pick_shortcut_activated = true;
        return true;
      }
      if (fu == max::shellui::folders::FolderUri::OpenEdit) {
        g_ui.folder_edit_shortcut_activated = true;
        return true;
      }
    }

    return false; // No redirect needed
  }
  
  bool uri_boot_hook(MonoString* uri, int opt, MonoString* titleIdForBootAction) {
    const auto orig = max::shellui::runtime().hooks.boot_3;
    if (!shellui_hooks_are_ready())
      return orig ? orig(uri, opt, titleIdForBootAction) : false;

    const std::string original_uri = Mono_to_String(uri);
    const auto fu_pre = max::shellui::folders::handle_folder_uri(original_uri);
    if (fu_pre == max::shellui::folders::FolderUri::OpenRename ||
        fu_pre == max::shellui::folders::FolderUri::Done) {
      return true;
    }

    MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
    if(handle_uri_boot_common(uri, opt, titleIdForBootAction)) {
      MonoString *target = dom ? mono_string_new(dom, shellui_debug_settings_toolbox_uri()) : uri;
      return orig ? orig(target ? target : uri, opt, titleIdForBootAction) : false;
    }

    // On 11.6+, appdb Debug Settings and other deeplinks must avoid the RN screen.
    const std::string rewritten = shellui_rewrite_debug_settings_route(original_uri);
    if (rewritten != original_uri) {
      LOG_DEBUG("Boot: rewrite debug_settings → old: %s", rewritten.c_str());
      MonoString *target = dom ? mono_string_new(dom, rewritten.c_str()) : uri;
      return orig ? orig(target ? target : uri, opt, titleIdForBootAction) : false;
    }

    return orig ? orig(uri, opt, titleIdForBootAction) : false;
  }
  
  bool uri_boot_hook_2(MonoString* uri, int opt) {
    const auto orig = max::shellui::runtime().hooks.boot_2;
    if (!shellui_hooks_are_ready())
      return orig ? orig(uri, opt) : false;

    const std::string original_uri = Mono_to_String(uri);
    LOG_DEBUG("uri_boot_hook_2: %s, opt: %i", original_uri.c_str(), opt);
    const auto fu_pre = max::shellui::folders::handle_folder_uri(original_uri);
    if (fu_pre == max::shellui::folders::FolderUri::OpenRename ||
        fu_pre == max::shellui::folders::FolderUri::Done) {
      return true;
    }

    MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
    if(handle_uri_boot_common(uri, opt, nullptr)) {
      // Redirect to debug settings (no titleId parameter for older fw).
      MonoString *target = dom ? mono_string_new(dom, shellui_debug_settings_toolbox_uri_simple()) : uri;
      return orig ? orig(target ? target : uri, opt) : false;
    }

    const std::string rewritten = shellui_rewrite_debug_settings_route(original_uri);
    if (rewritten != original_uri) {
      LOG_DEBUG("Boot2: rewrite debug_settings → old: %s", rewritten.c_str());
      MonoString *target = dom ? mono_string_new(dom, rewritten.c_str()) : uri;
      return orig ? orig(target ? target : uri, opt) : false;
    }

    return orig ? orig(uri, opt) : false;
  }

  GamePadData GetData_hook(int deviceIndex) {
    const auto orig = max::shellui::runtime().hooks.gamepad_get_data;
    GamePadData result = orig ? orig(deviceIndex) : GamePadData{};

    /*
     * During startup hook installation and staggered RNPS reloads, return an
     * idle controller snapshot (after polling the real GetData so underlying
     * input buffers stay coherent) so user button presses cannot race live
     * ReactUI teardown/remount.
     */
    if (max::shellui::shellui_startup_should_suppress_input()) {
      result.Buttons = None;
      result.ButtonsPrev = None;
      result.ButtonsDown = None;
      result.ButtonsUp = None;
      result.AnalogLeftX = 0.0f;
      result.AnalogLeftY = 0.0f;
      result.AnalogRightX = 0.0f;
      result.AnalogRightY = 0.0f;
      return result;
    }

    if (!shellui_hooks_are_ready())
      return result;

    if (max::shellui::quick_drawer::is_open() &&
        max::shellui::quick_drawer::consume_gamepad(result)) {
      result.Buttons = None;
      result.ButtonsPrev = None;
      result.ButtonsDown = None;
      result.ButtonsUp = None;
      result.AnalogLeftX = 0.0f;
      result.AnalogLeftY = 0.0f;
      result.AnalogRightX = 0.0f;
      result.AnalogRightY = 0.0f;
      return result;
    }

    bool cheas_sc_activated = false;
    bool toolbox_sc_activated = false;
  
    const std::chrono::milliseconds LONG_PRESS_DURATION(1000); // 1 second
  
    // Static variables for Cheats shortcut hold detection
    static bool cheats_pressed = false;
    static std::chrono::steady_clock::time_point cheats_press_start;
    static bool cheats_long_press_triggered = false;
  
    // Static variables for Toolbox shortcut hold detection
    static bool toolbox_pressed = false;
    static std::chrono::steady_clock::time_point toolbox_press_start;
    static bool toolbox_long_press_triggered = false;

    // Static variables for Quick Menu shortcut hold detection (L1 + R1 + Options)
    static bool quick_menu_pressed = false;
    static std::chrono::steady_clock::time_point quick_menu_press_start;
    static bool quick_menu_long_press_triggered = false;
    bool quick_menu_sc_activated = false;

    const max::Settings cfg = shellui_settings();
    // Cheats Shortcut
    if (cfg.cheats_shortcut_opt != CHEATS_SC_OFF) {
      bool cheats_buttons_held = false;
  
      switch (cfg.cheats_shortcut_opt) {
      case R3_L3:
        cheats_buttons_held = (result.Buttons & R3) && (result.Buttons & L3);
        break;
      case L2_TRIANGLE:
        cheats_buttons_held = (result.Buttons & L2) && (result.Buttons & Triangle);
        break;
      case LONG_OPTIONS:
        cheats_buttons_held = (result.Buttons & Option);
        break;
      default:
        break;
      }
  
      if (cheats_buttons_held) {
        if (!cheats_pressed) {
          cheats_pressed = true;
          cheats_press_start = std::chrono::steady_clock::now();
          cheats_long_press_triggered = false;
          LOG_DEBUG("Cheats buttons pressed - starting timer");
        } else {
          auto current_time = std::chrono::steady_clock::now();
          auto hold_duration = std::chrono::duration_cast < std::chrono::milliseconds > (
            current_time - cheats_press_start
          );
  
          // Log every 500ms to track progress
          static auto last_log_time = std::chrono::steady_clock::now();
          if (std::chrono::duration_cast < std::chrono::milliseconds > (
              current_time - last_log_time) >= std::chrono::milliseconds(500)) {
              LOG_DEBUG("Cheats buttons held for %lld ms (need %lld ms)",
              hold_duration.count(),
              LONG_PRESS_DURATION.count());
            last_log_time = current_time;
          }
  
          if (hold_duration >= LONG_PRESS_DURATION && !cheats_long_press_triggered) {
            LOG_DEBUG("Cheats long press threshold reached! Duration: %lld ms",
              hold_duration.count());
            cheas_sc_activated = true;
            cheats_long_press_triggered = true;
          }
        }
      } else {
        if (cheats_pressed) {
          auto current_time = std::chrono::steady_clock::now();
          auto hold_duration = std::chrono::duration_cast < std::chrono::milliseconds > (
            current_time - cheats_press_start
          );
          LOG_DEBUG("Cheats buttons released after %lld ms (needed %lld ms)",
            hold_duration.count(),
            LONG_PRESS_DURATION.count());
        }
        cheats_pressed = false;
        cheats_long_press_triggered = false;
      }
  
      if (cheas_sc_activated) {
        LOG_DEBUG("Cheats Shortcut Activated");
        GoToURI("MaxHEN?Cheats");
        result.Buttons = None; // Clear the Select button to prevent triggering other actions
        cheas_sc_activated = false; // Reset the flag
      }
    }
  
    // Toolbox Shortcut
    if (cfg.toolbox_shortcut_opt != TOOLBOX_SC_OFF) {
      bool toolbox_buttons_held = false;
  
      switch (cfg.toolbox_shortcut_opt) {
      case L2_R3:
        toolbox_buttons_held = (result.Buttons & L2) && (result.Buttons & R3);
        break;
      default:
        break;
      }
  
      if (toolbox_buttons_held) {
        if (!toolbox_pressed) {
          toolbox_pressed = true;
          toolbox_press_start = std::chrono::steady_clock::now();
          toolbox_long_press_triggered = false;
        } else {
          auto current_time = std::chrono::steady_clock::now();
          auto hold_duration = std::chrono::duration_cast < std::chrono::milliseconds > (
            current_time - toolbox_press_start
          );
  
          if (hold_duration >= LONG_PRESS_DURATION && !toolbox_long_press_triggered) {
            toolbox_sc_activated = true;
            toolbox_long_press_triggered = true;
          }
        }
      } else {
        toolbox_pressed = false;
        toolbox_long_press_triggered = false;
      }
  
      if (toolbox_sc_activated) {
        LOG_DEBUG("Toolbox Shortcut Activated");
        GoToURI(shellui_debug_settings_toolbox_uri());
        result.Buttons = None; // Clear the Select button to prevent triggering other actions
      }
    }

    // Quick Menu Shortcut (L1 + R1 + Options)
    if (cfg.quick_menu_shortcut_opt != 0) {
      const bool quick_menu_buttons_held =
          (result.Buttons & L1) && (result.Buttons & R1) &&
          (result.Buttons & Option);
      if (quick_menu_buttons_held) {
        if (!quick_menu_pressed) {
          quick_menu_pressed = true;
          quick_menu_press_start = std::chrono::steady_clock::now();
          quick_menu_long_press_triggered = false;
        } else {
          auto hold_duration =
              std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - quick_menu_press_start);
          if (hold_duration >= std::chrono::milliseconds(600) &&
              !quick_menu_long_press_triggered) {
            quick_menu_sc_activated = true;
            quick_menu_long_press_triggered = true;
          }
        }
      } else {
        quick_menu_pressed = false;
        quick_menu_long_press_triggered = false;
      }

      if (quick_menu_sc_activated) {
        LOG_DEBUG("Quick Menu Shortcut Activated -> Toggle UI2 Quick Drawer");
        max::shellui::quick_drawer::toggle();
        result.Buttons = None;
      }
    }
  
    if (result.Buttons & Option) {
      LOG_DEBUG("Option button pressed");
    }
  
    return result;
  }
