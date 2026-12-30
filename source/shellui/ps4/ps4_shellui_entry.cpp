/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) SceShellUI payload entry:
 * - Attaches to PS4 Mono runtime (libmonosgen-2.0)
 * - Hooks Sce.Vsh.ShellUI Settings & QuickMenu for MaxHEN Toolbox + Music Focus
 * - Runs Remote Music audio server (127.0.0.1:9081) + 8-channel BGM mute
 * - Hooks libScePad.sprx scePadReadState for:
 *     * L1 + R1 + OPTIONS (hold 600ms): MaxHEN Quick Menu shortcut
 *     * L1 + R1 + TRIANGLE (hold 600ms): Music Focus Mode (BGM Mute) toggle
 * - Patches libkernel debug gates for Full/Mini Debug Settings
 * - Serves UDP guard port (127.0.0.1:9088) for live reload/unload
 */

#include <max/console.h>
#include <max/detour.h>
#include <max/kernel_sdk.h>
#include <max/log.h>
#include <max/proc.h>
#include <max/proc_query.h>
#include <max/ipc_client.hpp>
#include <max/settings.hpp>
#include "max_cjson.hpp"

#include "ps4_shellui_audio.hpp"
#include "ps5_settings_ui.hpp"

extern "C" int sceKernelGetAppInfo(pid_t pid, void *info);

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
struct MonoDomain;
struct MonoThread;
struct MonoAssembly;
struct MonoImage;
struct MonoClass;
struct MonoMethod;
struct MonoObject;
struct MonoString;

int sceKernelDlsym(int handle, const char *symbol, void **addr);
int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                             uint32_t flags, void *opt, int *res);
}

namespace max::shellui::ps4 {
namespace {

constexpr uint16_t kGuardPort = 9088;
constexpr int kLibKernelHandle = 0x2001;

// Standard PS4 OrbisPad button bitmasks (ScePadData.buttons at offset 0)
constexpr uint32_t kPadOptions = 0x00000008u;
constexpr uint32_t kPadL1 = 0x00000400u;
constexpr uint32_t kPadR1 = 0x00000800u;
constexpr uint32_t kPadTriangle = 0x00001000u;
constexpr uint32_t kPadSquare = 0x00008000u;
constexpr auto kComboHoldMs = std::chrono::milliseconds(600);

struct OrbisNotifyReq {
  int32_t type;
  int32_t req_id;
  int32_t priority;
  int32_t msg_id;
  int32_t target_id;
  int32_t user_id;
  int32_t unk1;
  int32_t unk2;
  int32_t app_id;
  int32_t error_num;
  int32_t unk3;
  uint8_t use_icon_uri;
  char message[1024];
  char icon_uri[1024];
  char reserved[1024];
};

struct ScePadDataHead {
  uint32_t buttons;
  uint8_t rest[124];
};

struct QuickMenuEntry {
  const char *id;
  const char *title;
  const char *page;
};

constexpr QuickMenuEntry kQuickMenuEntries[] = {
    {"maxhen_qm_toolbox", "MaxHEN Toolbox", "maxhen_toolbox.xml"},
    {"maxhen_qm_music", "Music Focus Mode", "maxhen_music_focus.xml"},
    {"maxhen_qm_overlay", "Overlay & Telemetry", "maxhen_overlay.xml"},
    {"maxhen_qm_services", "Services", "maxhen_services.xml"},
    {"maxhen_qm_payloads", "Payloads", "maxhen_payloads.xml"},
    {"maxhen_qm_plugins", "Plugins", "maxhen_plugins.xml"},
    {"maxhen_qm_cheats", "Cheats", "maxhen_cheats.xml"},
    {"maxhen_qm_pkg", "Package Installer", "maxhen_pkg.xml"},
    {"maxhen_qm_config", "Configuration", "maxhen_config.xml"},
    {"maxhen_qm_about", "About & Credits", "maxhen_about.xml"},
};

using MonoGetRootDomainFn = MonoDomain *(*)();
using MonoThreadAttachFn = MonoThread *(*)(MonoDomain *);
using MonoThreadDetachFn = void (*)(MonoThread *);
using MonoDomainAssemblyOpenFn = MonoAssembly *(*)(MonoDomain *, const char *);
using MonoAssemblyGetImageFn = MonoImage *(*)(MonoAssembly *);
using MonoClassFromNameFn = MonoClass *(*)(MonoImage *, const char *,
                                           const char *);
using MonoClassGetMethodFromNameFn = MonoMethod *(*)(MonoClass *, const char *,
                                                     int);
using MonoCompileMethodFn = void *(*)(MonoMethod *);
using MonoRuntimeInvokeFn = MonoObject *(*)(MonoMethod *, void *, void **,
                                            MonoObject **);
using MonoStringNewFn = MonoString *(*)(MonoDomain *, const char *);
using MonoStringToUtf8Fn = char *(*)(MonoString *);
using MonoFreeFn = void (*)(void *);
using SendNotifyFn = int (*)(int, OrbisNotifyReq *, size_t, int);
using PadReadStateFn = int (*)(int, ScePadDataHead *);
using GetSocTempFn = int (*)(int, int *);
using GetCpuTempFn = int (*)(int *);
using GetFanDutyFn = int (*)(uint16_t *, uint64_t *);

std::string format_ps4_telemetry_line(bool fahrenheit) {
  static auto get_soc = reinterpret_cast<GetSocTempFn>(kernel_dynlib_dlsym(
      -1, static_cast<uint32_t>(kLibKernelHandle),
      "sceKernelGetSocSensorTemperature"));
  static auto get_cpu = reinterpret_cast<GetCpuTempFn>(kernel_dynlib_dlsym(
      -1, static_cast<uint32_t>(kLibKernelHandle),
      "sceKernelGetCpuTemperature"));
  static auto get_fan = reinterpret_cast<GetFanDutyFn>(kernel_dynlib_dlsym(
      -1, static_cast<uint32_t>(kLibKernelHandle),
      "sceKernelGetCurrentFanDuty"));

  int temp = -1;
  if (get_soc) {
    for (int s = 0; s < 4; ++s) {
      int v = 0;
      if (get_soc(s, &v) == 0 && v > 0 && v < 120) {
        temp = v;
        break;
      }
    }
  }
  if (temp < 0 && get_cpu) {
    int v = 0;
    if (get_cpu(&v) == 0 && v > 0 && v < 120)
      temp = v;
  }

  int fan_pct = -1;
  if (get_fan) {
    uint16_t raw = 0;
    uint64_t ch = 0;
    if (get_fan(&raw, &ch) == 0)
      fan_pct = static_cast<int>((static_cast<unsigned>(raw) * 100u) / 255u);
  }

  char buf[192]{};
  if (temp >= 0 && fan_pct >= 0) {
    const int shown = fahrenheit ? ((temp * 9) / 5 + 32) : temp;
    std::snprintf(buf, sizeof(buf), "PS4 APU: %d%s | Fan: %d%% | WebUI :9080",
                  shown, fahrenheit ? "F" : "C", fan_pct);
  } else if (temp >= 0) {
    const int shown = fahrenheit ? ((temp * 9) / 5 + 32) : temp;
    std::snprintf(buf, sizeof(buf), "PS4 APU: %d%s | WebUI :9080", shown,
                  fahrenheit ? "F" : "C");
  } else {
    std::snprintf(buf, sizeof(buf), "MaxHEN PS4 | WebUI :9080");
  }
  return buf;
}

struct MonoApi {
  MonoGetRootDomainFn get_root_domain = nullptr;
  MonoThreadAttachFn thread_attach = nullptr;
  MonoThreadDetachFn thread_detach = nullptr;
  MonoDomainAssemblyOpenFn domain_assembly_open = nullptr;
  MonoAssemblyGetImageFn assembly_get_image = nullptr;
  MonoClassFromNameFn class_from_name = nullptr;
  MonoClassGetMethodFromNameFn class_get_method = nullptr;
  MonoCompileMethodFn compile_method = nullptr;
  MonoRuntimeInvokeFn runtime_invoke = nullptr;
  MonoStringNewFn string_new = nullptr;
  MonoStringToUtf8Fn string_to_utf8 = nullptr;
  MonoFreeFn mono_free = nullptr;
};

MonoApi g_mono{};
SendNotifyFn g_send_notify = nullptr;
std::atomic<bool> g_running{true};
std::atomic<uint32_t> g_debug_gate{1};
DetourHandle g_debug_detours[3]{};
DetourHandle g_qm_text_detour{};
DetourHandle g_pad_detour{};
using QmTextFn = MonoString *(*)(MonoString *, MonoString *);
QmTextFn g_orig_qm_text = nullptr;
PadReadStateFn g_orig_pad_read_state = nullptr;
MonoMethod *g_goto_uri_method = nullptr;

int debug_gate_true() {
  return g_debug_gate.load(std::memory_order_acquire) ? 1 : 0;
}

void send_ps4_toast(const char *text) {
  if (!text || !text[0])
    return;
  if (!g_send_notify) {
    void *addr = reinterpret_cast<void *>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(kLibKernelHandle),
        "sceKernelSendNotificationRequest"));
    if (!addr) {
      (void)sceKernelDlsym(kLibKernelHandle, "sceKernelSendNotificationRequest",
                           &addr);
    }
    g_send_notify = reinterpret_cast<SendNotifyFn>(addr);
  }
  if (!g_send_notify)
    return;
  OrbisNotifyReq req{};
  req.target_id = -1;
  req.use_icon_uri = 1;
  std::snprintf(req.message, sizeof(req.message), "%s", text);
  std::snprintf(req.icon_uri, sizeof(req.icon_uri),
                "cxml://psnotification/tex_icon_system");
  (void)g_send_notify(0, &req, sizeof(req), 0);
}

struct NowPlaying {
  std::string title;
  std::string artist;
};

NowPlaying read_now_playing() {
  NowPlaying np;
  const char *paths[] = {"/data/MaxHEN/now_playing.txt",
                         "/user/data/MaxHEN/now_playing.txt"};
  FILE *fp = nullptr;
  for (const char *p : paths) {
    fp = std::fopen(p, "r");
    if (fp)
      break;
  }
  if (!fp)
    return np;
  char line[256]{};
  if (std::fgets(line, sizeof(line), fp)) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
      s.pop_back();
    np.title = s;
  }
  if (std::fgets(line, sizeof(line), fp)) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
      s.pop_back();
    np.artist = s;
  }
  std::fclose(fp);
  return np;
}

bool try_goto_uri(const char *uri) {
  if (!uri || !g_goto_uri_method || !g_mono.get_root_domain ||
      !g_mono.string_new || !g_mono.runtime_invoke) {
    return false;
  }
  MonoDomain *dom = g_mono.get_root_domain();
  if (!dom)
    return false;
  if (g_mono.thread_attach)
    (void)g_mono.thread_attach(dom);
  MonoString *s = g_mono.string_new(dom, uri);
  if (!s)
    return false;
  void *args[1] = {s};
  MonoObject *exc = nullptr;
  (void)g_mono.runtime_invoke(g_goto_uri_method, nullptr, args, &exc);
  return exc == nullptr;
}

void trigger_quick_menu_shortcut() {
  LOG_INFO("[MaxHEN-PS4] L1+R1+OPTIONS Quick Menu shortcut activated");
  const bool navigated = try_goto_uri("MaxHEN?QuickMenu") ||
                         try_goto_uri("pssettings:play?mode=settings");
  const bool focus = audio::is_focus_mode();
  char toast[256]{};
  if (navigated) {
    std::snprintf(toast, sizeof(toast),
                  "MaxHEN Quick Menu | WebUI :9080 | Music Focus: %s",
                  focus ? "ON" : "OFF");
  } else {
    std::snprintf(toast, sizeof(toast),
                  "MaxHEN PS4 | WebUI :9080 | Hold L1+R1+Triangle: Music Focus (%s)",
                  focus ? "ON" : "OFF");
  }
  send_ps4_toast(toast);
}

void trigger_music_focus_toggle() {
  const bool next = !audio::is_focus_mode();
  audio::set_focus_mode(next);
  const NowPlaying np = read_now_playing();
  char toast[256]{};
  if (next && !np.title.empty()) {
    std::snprintf(toast, sizeof(toast), "Music Focus ON (BGM Muted) — %s",
                  np.title.c_str());
  } else {
    std::snprintf(toast, sizeof(toast), "Music Focus %s (Home BGM %s)",
                  next ? "ON" : "OFF", next ? "Muted" : "Restored");
  }
  LOG_INFO("[MaxHEN-PS4] %s", toast);
  send_ps4_toast(toast);
}

int pad_read_state_hook(int handle, ScePadDataHead *data) {
  const int rc = g_orig_pad_read_state ? g_orig_pad_read_state(handle, data) : -1;
  if (rc != 0 || !data || !g_running.load(std::memory_order_acquire))
    return rc;

  static std::mutex g_pad_combo_mu;
  static bool qm_pressed = false;
  static std::chrono::steady_clock::time_point qm_start{};
  static bool qm_fired = false;

  static bool mf_pressed = false;
  static std::chrono::steady_clock::time_point mf_start{};
  static bool mf_fired = false;

  static bool ov_pressed = false;
  static std::chrono::steady_clock::time_point ov_start{};
  static bool ov_fired = false;

  bool do_qm = false;
  bool do_mf = false;
  bool do_ov = false;
  const uint32_t b = data->buttons;
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lk(g_pad_combo_mu);
    const bool qm_held =
        (b & kPadL1) != 0 && (b & kPadR1) != 0 && (b & kPadOptions) != 0;
    if (qm_held) {
      if (!qm_pressed) {
        qm_pressed = true;
        qm_start = now;
        qm_fired = false;
      } else if (!qm_fired && (now - qm_start) >= kComboHoldMs) {
        qm_fired = true;
        do_qm = true;
      }
    } else {
      qm_pressed = false;
      qm_fired = false;
    }

    const bool mf_held =
        (b & kPadL1) != 0 && (b & kPadR1) != 0 && (b & kPadTriangle) != 0;
    if (mf_held) {
      if (!mf_pressed) {
        mf_pressed = true;
        mf_start = now;
        mf_fired = false;
      } else if (!mf_fired && (now - mf_start) >= kComboHoldMs) {
        mf_fired = true;
        do_mf = true;
      }
    } else {
      mf_pressed = false;
      mf_fired = false;
    }

    const bool ov_held =
        (b & kPadL1) != 0 && (b & kPadR1) != 0 && (b & kPadSquare) != 0;
    if (ov_held) {
      if (!ov_pressed) {
        ov_pressed = true;
        ov_start = now;
        ov_fired = false;
      } else if (!ov_fired && (now - ov_start) >= kComboHoldMs) {
        ov_fired = true;
        do_ov = true;
      }
    } else {
      ov_pressed = false;
      ov_fired = false;
    }
  }

  if (do_qm) {
    data->buttons = 0;
    trigger_quick_menu_shortcut();
  }
  if (do_mf) {
    data->buttons = 0;
    trigger_music_focus_toggle();
  }
  if (do_ov) {
    data->buttons = 0;
    const std::string line = format_ps4_telemetry_line(false);
    LOG_INFO("[MaxHEN-PS4] Telemetry: %s", line.c_str());
    send_ps4_toast(line.c_str());
  }

  return rc;
}

void install_pad_combo_hook() {
  int mod = get_module_handle(getpid(), "libScePad.sprx");
  if (mod < 0) {
    mod = sceKernelLoadStartModule("/system/common/lib/libScePad.sprx", 0,
                                   nullptr, 0, nullptr, nullptr);
  }
  if (mod < 0) {
    LOG_WARN("[MaxHEN-PS4] libScePad.sprx not found (mod=0x%x)", mod);
    return;
  }
  void *addr = reinterpret_cast<void *>(kernel_dynlib_dlsym(
      -1, static_cast<uint32_t>(mod), "scePadReadState"));
  if (addr &&
      DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(addr),
                               reinterpret_cast<void *>(&pad_read_state_hook),
                               &g_pad_detour)) {
    g_orig_pad_read_state =
        reinterpret_cast<PadReadStateFn>(g_pad_detour.trampoline);
    LOG_INFO("[MaxHEN-PS4] hooked scePadReadState (L1+R1+Options / L1+R1+Triangle)");
  } else {
    LOG_WARN("[MaxHEN-PS4] failed to hook scePadReadState addr=%p", addr);
  }
}

bool resolve_mono_api() {
  const int h = get_module_handle(getpid(), "libmonosgen-2.0.sprx");
  if (h < 0) {
    LOG_ERROR("[MaxHEN-PS4] libmonosgen-2.0.sprx not found");
    return false;
  }
  auto sym = [&](const char *name) -> void * {
    return reinterpret_cast<void *>(
        kernel_dynlib_dlsym(-1, static_cast<uint32_t>(h), name));
  };
  g_mono.get_root_domain =
      reinterpret_cast<MonoGetRootDomainFn>(sym("mono_get_root_domain"));
  g_mono.thread_attach =
      reinterpret_cast<MonoThreadAttachFn>(sym("mono_thread_attach"));
  g_mono.thread_detach =
      reinterpret_cast<MonoThreadDetachFn>(sym("mono_thread_detach"));
  g_mono.domain_assembly_open = reinterpret_cast<MonoDomainAssemblyOpenFn>(
      sym("mono_domain_assembly_open"));
  g_mono.assembly_get_image =
      reinterpret_cast<MonoAssemblyGetImageFn>(sym("mono_assembly_get_image"));
  g_mono.class_from_name =
      reinterpret_cast<MonoClassFromNameFn>(sym("mono_class_from_name"));
  g_mono.class_get_method = reinterpret_cast<MonoClassGetMethodFromNameFn>(
      sym("mono_class_get_method_from_name"));
  g_mono.compile_method =
      reinterpret_cast<MonoCompileMethodFn>(sym("mono_compile_method"));
  g_mono.runtime_invoke =
      reinterpret_cast<MonoRuntimeInvokeFn>(sym("mono_runtime_invoke"));
  g_mono.string_new =
      reinterpret_cast<MonoStringNewFn>(sym("mono_string_new"));
  g_mono.string_to_utf8 =
      reinterpret_cast<MonoStringToUtf8Fn>(sym("mono_string_to_utf8"));
  g_mono.mono_free =
      reinterpret_cast<MonoFreeFn>(sym("mono_free"));

  return g_mono.get_root_domain && g_mono.thread_attach &&
         g_mono.class_from_name && g_mono.class_get_method &&
         g_mono.compile_method && g_mono.string_new;
}

void install_debug_gates() {
  static constexpr const char *kSymbols[3] = {
      "sceKernelIsTestKit",
      "sceKernelIsDevKit",
      "sceKernelIsDebugMode",
  };
  for (size_t i = 0; i < 3; ++i) {
    void *addr = reinterpret_cast<void *>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(kLibKernelHandle), kSymbols[i]));
    if (!addr)
      (void)sceKernelDlsym(kLibKernelHandle, kSymbols[i], &addr);
    if (addr &&
        DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(addr),
                                 reinterpret_cast<void *>(&debug_gate_true),
                                 &g_debug_detours[i])) {
      LOG_INFO("[MaxHEN-PS4] patched debug gate: %s", kSymbols[i]);
    }
  }
}

MonoString *quick_menu_text_hook(MonoString *prefix, MonoString *id) {
  if (g_running.load(std::memory_order_acquire) && id && g_mono.string_to_utf8 &&
      g_mono.string_new && g_mono.get_root_domain) {
    char *utf8 = g_mono.string_to_utf8(id);
    if (utf8) {
      const char *match = nullptr;
      if (std::strcmp(utf8, "maxhen_quickmenu") == 0) {
        match = "★ MaxHEN";
      } else {
        for (const auto &entry : kQuickMenuEntries) {
          if (std::strcmp(utf8, entry.id) == 0) {
            match = entry.title;
            break;
          }
        }
      }
      if (g_mono.mono_free)
        g_mono.mono_free(utf8);
      if (match) {
        MonoDomain *dom = g_mono.get_root_domain();
        if (dom)
          return g_mono.string_new(dom, match);
      }
    }
  }
  return g_orig_qm_text ? g_orig_qm_text(prefix, id) : id;
}

std::string build_ps4_page_xml(const std::string &res_name) {
  if (res_name.find("maxhen_music_focus.xml") != std::string::npos) {
    const NowPlaying np = read_now_playing();
    const std::string title =
        np.title.empty() ? "No Remote Music Playing" : np.title;
    const std::string sub =
        np.artist.empty() ? "Stream music from WebUI Studio (:9080)" : np.artist;
    ps5ui::Page page("id_maxhen_music_focus", "MaxHEN Music Focus (PS4)");
    page.button("id_mf_now", title, sub)
        .toggle("id_mf_mute", "Mute Home/Game BGM (8-Channel)",
                audio::is_focus_mode(),
                "Shortcut: Hold L1 + R1 + Triangle (600ms)")
        .label("id_mf_hint",
               "Remote Music audio streams cleanly via ShellUI (:9081)",
               ps5ui::Style::Center);
    return page.build();
  }
  if (res_name.find("maxhen_pkg.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_pkg", "Package Installer (PS4)");
    page.label("id_pkg_info",
               "Place PS4 .pkg files in /data/pkg or /mnt/usb0",
               ps5ui::Style::Center)
        .button("id_pkg_scan", "Scan & Install Packages",
                "Also available via WebUI Remote PKG Installer (:9080)");
    return page.build();
  }
  if (res_name.find("maxhen_payloads.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_payloads", "Payloads (PS4)");
    page.label("id_pl_info",
               "Place .bin / .elf payloads in /data/MaxHEN/payloads",
               ps5ui::Style::Center)
        .button("id_pl_binldr", "BIN/ELF Loader (:9090)",
                "Send payloads to PS4 port 9090");
    return page.build();
  }
  if (res_name.find("maxhen_plugins.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_plugins", "Plugins (PS4)");
    page.label("id_prx_info",
               "Place PRX plugins in /data/MaxHEN/plugins",
               ps5ui::Style::Center);
    return page.build();
  }
  if (res_name.find("maxhen_cheats.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_cheats", "Cheats (PS4)");
    max_bigapp_process_t proc{};
    const int rrc = max_resolve_running_bigapp(&proc);
    std::string active_tid;
    if ((rrc == 0 || rrc == -2) && proc.pid > 0) {
      if (proc.session_generation == 0) proc.session_generation = 1;
      struct {
        uint32_t app_id;
        uint64_t unk1;
        uint32_t unk2;
        char title_id[16];
        uint8_t pad[96];
      } ainfo{};
      if (sceKernelGetAppInfo(proc.pid, &ainfo) == 0 && ainfo.title_id[0] != '\0') {
        active_tid.assign(ainfo.title_id,
                          strnlen(ainfo.title_id, sizeof(ainfo.title_id)));
      }
    }
    if (!active_tid.empty() && proc.pid > 0) {
      std::string cheats_json;
      if (IPC_Client::get_instance(true).get_game_cheats(
              active_tid, cheats_json, "runtime", proc.pid, proc.appid,
              proc.process_name[0] ? proc.process_name : "eboot.bin",
              proc.session_generation)) {
        max_cjson::Root root(cheats_json);
        cJSON *arr = root ? cJSON_GetObjectItem(root.get(), "cheats") : nullptr;
        if (arr && cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0) {
          cJSON *item = nullptr;
          int idx = 0;
          cJSON_ArrayForEach(item, arr) {
            const char *cname = max_cjson::string_item(item, "name", "Cheat");
            const bool en = max_cjson::bool_item(item, "enabled");
            page.toggle("id_ps4_cht_" + std::to_string(idx++), cname, en,
                        std::nullopt, "Toggle in WebUI (:9080)");
          }
          return page.build();
        }
      }
      page.label("id_cht_info",
                 "No cheats found for " + active_tid + " — manage in WebUI (:9080)",
                 ps5ui::Style::Center);
    } else {
      page.label("id_cht_info",
                 "Launch a game first, then open Cheats (or WebUI :9080)",
                 ps5ui::Style::Center);
    }
    return page.build();
  }
  if (res_name.find("maxhen_overlay.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_overlay", "Overlay & Telemetry (PS4)");
    page.button("id_ov_live", "Live Console Telemetry",
                format_ps4_telemetry_line(false))
        .label("id_ov_hint",
               "Hold L1 + R1 + Square (600ms) for instant APU/Fan telemetry toast",
               ps5ui::Style::Center)
        .label("id_ov_web",
               "Customize RGB colors, alpha, °C/°F, position & metrics in WebUI (:9080)",
               ps5ui::Style::Center);
    return page.build();
  }
  if (res_name.find("maxhen_services.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_services", "Services (PS4)");
    page.label("id_svc_core",
               "WebUI Studio (:9080)  •  ELF Loader (:9021)  •  BIN Loader (:9090)",
               ps5ui::Style::Center)
        .label("id_svc_extra",
               "FTP (:2121)  •  Klog (:3232)  •  shsrv (:2323)  •  gdbsrv (:2159)  •  rpcsrv (:733)",
               ps5ui::Style::Center)
        .label("id_svc_cfg",
               "Toggle services in /data/MaxHEN/config.ini or WebUI Studio (:9080)",
               ps5ui::Style::Center);
    return page.build();
  }
  if (res_name.find("maxhen_about.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_about", "About & Credits");
    page.label("id_ab_title", "MaxHEN (PS5 & PS4) — Made by Ezio/Ramesh",
               ps5ui::Style::Center)
        .label("id_ab_c1",
               "ItsJokerZz (nexHEN)   LightningMods (etaHEN)   SiSTRo (GoldHEN)",
               ps5ui::Style::Center)
        .label("id_ab_c2",
               "John Tornblom   EchoStretch   Specter   Sleirsgoevy   earthonion",
               ps5ui::Style::Center)
        .label("id_ab_c3",
               "OSM (Master Odin)   Flatz   qwertyoruiopz   fail0verflow   Kiwidog",
               ps5ui::Style::Center)
        .label("id_ab_c4",
               "ChendoChap   Drakmor   Buzzer-re   Znullptr   Al-Azif   BestPig",
               ps5ui::Style::Center)
        .label("id_ab_c5",
               "Sonic-Iso   zecoxao   SocraticBliss   Biorn1950   idc   Joonie",
               ps5ui::Style::Center)
        .label("id_ab_c6",
               "Vortex   red_prig   Kernel Panic   TheMagicalBlob   illusionyy   Bucanero",
               ps5ui::Style::Center)
        .label("id_ab_refs",
               "Refs: nexHEN • etaHEN • OpenGoldHEN • Orbis Toolbox • kstuff • NineS • Payload SDK",
               ps5ui::Style::Center);
    return page.build();
  }
  if (res_name.find("maxhen_config.xml") != std::string::npos) {
    ps5ui::Page page("id_maxhen_config", "Configuration (PS4)");
    page.toggle("id_cfg_debug", "Debug Settings (Full)",
                g_debug_gate.load(std::memory_order_acquire) != 0,
                "Unlock PS4 Debug Settings in System Settings")
        .button("id_cfg_fan", "Adaptive Fan Target (PS4)",
                "Auto-adapts Slow/Medium/Fast/Max via 28-byte Syscon servo; set target in Toolbox or WebUI (:9080)")
        .label("id_cfg_credit", "MaxHEN PS4 — Made by Ezio/Ramesh",
               ps5ui::Style::Center);
    return page.build();
  }

  ps5ui::Page page("id_maxhen_toolbox", "★ MaxHEN Toolbox (PS4)");
  page.button("id_ps4_open_browser", "🌐 Open MaxHEN Studio Browser",
              "WebUI Studio (:9080) — open http://127.0.0.1:9080/ in PS4 Browser")
      .link("id_ps4_music", "Music Focus Mode", "maxhen_music_focus.xml",
            "Mute Home BGM & view Remote Music now-playing")
      .link("id_ps4_overlay", "Overlay & Telemetry", "maxhen_overlay.xml",
            "Live APU/Fan stats & RGB overlay customization")
      .link("id_ps4_services", "Services", "maxhen_services.xml",
            "WebUI, FTP, ELF/BIN loader, Klog, shsrv, gdbsrv, rpcsrv")
      .link("id_ps4_pkg", "Package Installer", "maxhen_pkg.xml",
            "Install PKG files from /data/pkg, USB, or WebUI (:9080)")
      .link("id_ps4_payloads", "Payloads", "maxhen_payloads.xml",
            "Load ELF/BIN payloads from /data/MaxHEN/payloads")
      .link("id_ps4_plugins", "Plugins", "maxhen_plugins.xml",
            "Manage per-game PRX plugins")
      .link("id_ps4_cheats", "Cheats", "maxhen_cheats.xml",
            "Toggle GoldHEN/MaxHEN cheats for the active game")
      .link("id_ps4_config", "Configuration", "maxhen_config.xml",
            "Adaptive fan control, QoL, and WebUI (:9080)")
      .link("id_ps4_about", "About & Credits", "maxhen_about.xml",
            "MaxHEN, nexHEN, etaHEN, GoldHEN & scene credits")
      .label("id_ps4_credit", "MaxHEN PS4 — Made by Ezio/Ramesh",
             ps5ui::Style::Center);
  return page.build();
}

void install_quick_menu_hooks(MonoDomain *domain) {
  if (!g_mono.domain_assembly_open || !g_mono.assembly_get_image)
    return;
  MonoAssembly *asm_ui = g_mono.domain_assembly_open(
      domain, "/system/vsh/app/NPXS20001/Sce.Vsh.ShellUI.dll");
  if (!asm_ui)
    return;
  MonoImage *img = g_mono.assembly_get_image(asm_ui);
  if (!img)
    return;

  MonoClass *qm_cls = g_mono.class_from_name(
      img, "Sce.Vsh.ShellUI.QuickMenu", "QuickMenuUtil");
  if (qm_cls) {
    MonoMethod *m = g_mono.class_get_method(qm_cls, "GetText", 2);
    void *addr = m ? g_mono.compile_method(m) : nullptr;
    if (addr &&
        DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(addr),
                                 reinterpret_cast<void *>(&quick_menu_text_hook),
                                 &g_qm_text_detour)) {
      g_orig_qm_text = reinterpret_cast<QmTextFn>(g_qm_text_detour.trampoline);
      LOG_INFO("[MaxHEN-PS4] hooked QuickMenuUtil.GetText");
    }
  }

  // Optional URI router for L1+R1+OPTIONS Quick Menu launch
  MonoClass *uri_cls = g_mono.class_from_name(
      img, "Sce.Vsh.ShellUI.Settings.Core", "SettingUri");
  if (!uri_cls) {
    uri_cls = g_mono.class_from_name(
        img, "Sce.Vsh.ShellUI.AppSystem", "UriManager");
  }
  if (uri_cls) {
    g_goto_uri_method = g_mono.class_get_method(uri_cls, "GoToURI", 1);
    if (!g_goto_uri_method)
      g_goto_uri_method = g_mono.class_get_method(uri_cls, "OpenUri", 1);
  }
}

void *guard_worker(void *) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0)
    return nullptr;
  const int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(kGuardPort);
  if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return nullptr;
  }
  LOG_INFO("[MaxHEN-PS4] ShellUI guard listening on 127.0.0.1:%u", kGuardPort);

  while (g_running.load(std::memory_order_acquire)) {
    uint32_t cmd = 0;
    sockaddr_in peer{};
    socklen_t peer_len = sizeof(peer);
    const ssize_t n =
        ::recvfrom(fd, &cmd, sizeof(cmd), 0,
                   reinterpret_cast<sockaddr *>(&peer), &peer_len);
    if (n != static_cast<ssize_t>(sizeof(cmd)))
      continue;
    uintptr_t reply = 1;
    if (cmd == 2) {
      g_running.store(false, std::memory_order_release);
      reply = 0;
    }
    (void)::sendto(fd, &reply, sizeof(reply), 0,
                   reinterpret_cast<const sockaddr *>(&peer), peer_len);
  }
  ::close(fd);
  return nullptr;
}

} // namespace
} // namespace max::shellui::ps4

int main(void) {
  LOG_INFO("[MaxHEN-PS4] ShellUI payload starting on %s", MAX_CONSOLE_NAME);
  max::shellui::ps4::install_debug_gates();
  (void)max::shellui::ps4::audio::start();
  max::shellui::ps4::install_pad_combo_hook();

  if (max::shellui::ps4::resolve_mono_api()) {
    MonoDomain *dom = max::shellui::ps4::g_mono.get_root_domain();
    if (dom) {
      MonoThread *thr = max::shellui::ps4::g_mono.thread_attach(dom);
      max::shellui::ps4::install_quick_menu_hooks(dom);
      const std::string xml =
          max::shellui::ps4::build_ps4_page_xml("maxhen_toolbox.xml");
      LOG_INFO("[MaxHEN-PS4] Toolbox XML ready (%zu bytes)", xml.size());
      if (thr && max::shellui::ps4::g_mono.thread_detach)
        max::shellui::ps4::g_mono.thread_detach(thr);
    }
  }

  max::shellui::ps4::send_ps4_toast(
      "MaxHEN PS4 Active | WebUI :9080 | L1+R1+Options");

  pthread_t tid{};
  if (pthread_create(&tid, nullptr, max::shellui::ps4::guard_worker, nullptr) ==
      0) {
    pthread_join(tid, nullptr);
  }
  max::shellui::ps4::audio::stop();
  (void)RevertDetour(&max::shellui::ps4::g_pad_detour);
  (void)RevertDetour(&max::shellui::ps4::g_qm_text_detour);
  for (auto &d : max::shellui::ps4::g_debug_detours)
    (void)RevertDetour(&d);
  return 0;
}
