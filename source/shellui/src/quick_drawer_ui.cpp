/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Phase 2: Native PUI UI2 In-Game Quick-Access Side Drawer ("Obsidian Atelier").
 *
 * Renders directly onto the Game ContainerScene RootWidget so it works over
 * live gameplay as well as HomeUI without leaving the current app.
 */

#include "quick_drawer_ui.hpp"

#include "debug_settings_route_runtime.hpp"
#include "external_symbols.hpp"
#include "folders.hpp"
#include "hooked_funcs.hpp"
#include "ipc.hpp"
#include "shellui_audio.hpp"
#include "shellui_runtime.hpp"
#include "shellui_state.hpp"
#include "toolbox_hero_ui.hpp"

#include <max/log.h>
#include <max/proc_query.h>
#include <max/settings.hpp>
#include <max/version.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <string>
#include <unistd.h>
#include <vector>

bool resolve_root_dimensions(MonoObject *root, float *screen_w,
                             float *screen_h);

namespace max::shellui::quick_drawer {
namespace {

constexpr const char *kUi2Ns = "Sce.PlayStation.PUI.UI2";
constexpr int kTabCount = 4;
constexpr int kMaxRows = 6;
constexpr float kDrawerW = 560.0f;
constexpr float kMarginY = 48.0f;
constexpr float kMarginRight = 40.0f;

constexpr const char *kTabTitles[kTabCount] = {"Live", "Servers", "Tools",
                                               "Theme"};

enum class RowAction : int {
  None = 0,
  ToggleOverlay,
  ToggleFps,
  ToggleFan,
  ToggleFanCurve,
  Toggle120Hz,
  ToggleBgmMute,
  ToggleSvcFtp,
  ToggleSvcKlog,
  ToggleSvcBin,
  ToggleSvcSh,
  ToggleSvcGdb,
  ToggleSvcRpc,
  OpenToolbox,
  OpenCheats,
  OpenMusicFocus,
  OpenHomeHub,
  KillRunningGame,
  AccentAmber,
  AccentPs5,
  AccentEmerald,
  AccentCrimson,
  AccentCyan,
};

struct RowSpec {
  const char *label;
  RowAction action;
  bool is_toggle;
};

constexpr RowSpec kTabRows[kTabCount][kMaxRows] = {
    // Tab 0: Live
    {
        {"Performance Overlay", RowAction::ToggleOverlay, true},
        {"FPS Counter", RowAction::ToggleFps, true},
        {"Custom Fan Control", RowAction::ToggleFan, true},
        {"Dynamic Fan Curve", RowAction::ToggleFanCurve, true},
        {"Force 120Hz Output", RowAction::Toggle120Hz, true},
        {"Mute 8-ch Home/Game BGM", RowAction::ToggleBgmMute, true},
    },
    // Tab 1: Servers
    {
        {"FTP Server (ftpsrv :2121)", RowAction::ToggleSvcFtp, true},
        {"Klog Server (klogsrv :3232)", RowAction::ToggleSvcKlog, true},
        {"BIN/ELF Loader (:9090)", RowAction::ToggleSvcBin, true},
        {"Shell Server (shsrv :2323)", RowAction::ToggleSvcSh, true},
        {"GDB Server (gdbsrv :2159)", RowAction::ToggleSvcGdb, true},
        {"RPC Server (rpcsrv :733)", RowAction::ToggleSvcRpc, true},
    },
    // Tab 2: Tools
    {
        {"Open Full MaxHEN Toolbox", RowAction::OpenToolbox, false},
        {"Browse Game Cheats", RowAction::OpenCheats, false},
        {"Music Focus Mode", RowAction::OpenMusicFocus, false},
        {"HomeUI MaxHEN Hub (RNPS)", RowAction::OpenHomeHub, false},
        {"Kill Foreground Game", RowAction::KillRunningGame, false},
        {nullptr, RowAction::None, false},
    },
    // Tab 3: Theme
    {
        {"Solar Amber (Default)", RowAction::AccentAmber, true},
        {"Cobalt Pro (PS5 Blue)", RowAction::AccentPs5, true},
        {"Matrix Pulse (Emerald)", RowAction::AccentEmerald, true},
        {"Redline (Crimson)", RowAction::AccentCrimson, true},
        {"Ice Telemetry (Cyan)", RowAction::AccentCyan, true},
        {nullptr, RowAction::None, false},
    },
};

int row_count_for_tab(int tab) {
  if (tab < 0 || tab >= kTabCount)
    return 0;
  int n = 0;
  while (n < kMaxRows && kTabRows[tab][n].label != nullptr)
    ++n;
  return n;
}

struct DrawerAccentRgb {
  float r, g, b;
};

DrawerAccentRgb accent_rgb_for_name(const std::string &name) {
  if (name == "ps5")
    return {0.04f, 0.52f, 1.00f};
  if (name == "emerald")
    return {0.20f, 0.83f, 0.60f};
  if (name == "crimson")
    return {0.98f, 0.30f, 0.45f};
  if (name == "cyan" || name == "ice")
    return {0.13f, 0.83f, 0.93f};
  return {0.96f, 0.72f, 0.31f}; // Solar Amber
}

struct Ui2Thunks {
  using SetFloatFn = void (*)(MonoObject *, float);
  using SetStringFn = void (*)(MonoObject *, MonoString *);
  using RemoveFn = void (*)(MonoObject *);

  MonoImage *bound_pui = nullptr;
  SetFloatFn panel_x = nullptr;
  SetFloatFn panel_bg_opacity = nullptr;
  SetStringFn label_text = nullptr;
  RemoveFn widget_remove = nullptr;
};

Ui2Thunks g_thunks{};

MonoDomain *current_domain() {
  MonoDomain *dom = mono_domain_get ? mono_domain_get() : nullptr;
  return dom ? dom : Root_Domain;
}

template <typename Fn>
Fn compile_setter(MonoClass *klass, const char *prop_name) {
  if (!klass || !mono_class_get_property_from_name ||
      !mono_property_get_set_method || !mono_compile_method)
    return nullptr;
  MonoProperty *prop = mono_class_get_property_from_name(klass, prop_name);
  MonoMethod *setter = prop ? mono_property_get_set_method(prop) : nullptr;
  const uint64_t addr = setter ? mono_compile_method(setter) : 0;
  return reinterpret_cast<Fn>(addr);
}

Ui2Thunks &ensure_thunks() {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !mono_class_from_name)
    return g_thunks;
  if (g_thunks.bound_pui != pui) {
    g_thunks = {};
    g_thunks.bound_pui = pui;
  }
  if (!g_thunks.panel_x) {
    MonoClass *panel_cls = mono_class_from_name(pui, kUi2Ns, "Panel");
    g_thunks.panel_x = compile_setter<Ui2Thunks::SetFloatFn>(panel_cls, "X");
    g_thunks.panel_bg_opacity =
        compile_setter<Ui2Thunks::SetFloatFn>(panel_cls, "BackgroundOpacity");
  }
  if (!g_thunks.label_text) {
    MonoClass *label_cls = mono_class_from_name(pui, kUi2Ns, "Label");
    g_thunks.label_text =
        compile_setter<Ui2Thunks::SetStringFn>(label_cls, "Text");
  }
  if (!g_thunks.widget_remove) {
    MonoClass *widget_cls = mono_class_from_name(pui, kUi2Ns, "Widget");
    const uint64_t addr =
        Get_Address_of_Method(pui, widget_cls, "RemoveFromParent", 0);
    g_thunks.widget_remove = reinterpret_cast<Ui2Thunks::RemoveFn>(addr);
  }
  return g_thunks;
}

MonoObject *find_root_widget() {
  auto &rt = max::shellui::runtime();
  if (!rt.mono.pui_img || !rt.game_scene())
    return nullptr;
  return Get_Property<MonoObject *>(rt.mono.pui_img, kUi2Ns, "Scene",
                                    rt.game_scene(), "RootWidget");
}

uint32_t pin_obj(MonoObject *obj) {
  return (obj && mono_gchandle_new) ? mono_gchandle_new(obj, /*pinned=*/1) : 0;
}

void unpin_obj(uint32_t &h, MonoObject *&obj) {
  if (h && mono_gchandle_free)
    mono_gchandle_free(h);
  h = 0;
  obj = nullptr;
}

MonoObject *create_ui2_panel(MonoObject *parent, const char *name, float x,
                             float y, float w, float h, float r, float g,
                             float b, float a) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *dom = current_domain();
  if (!parent || !pui || !dom || !mono_string_new)
    return nullptr;
  MonoClass *panelClass = mono_class_from_name(pui, kUi2Ns, "Panel");
  if (!panelClass)
    return nullptr;
  MonoObject *panel = New_Object(panelClass);
  if (!panel)
    return nullptr;
  mono_runtime_object_init(panel);
  if (name)
    Set_Property(panelClass, panel, "Name", mono_string_new(dom, name));
  Set_Property(panelClass, panel, "X", x);
  Set_Property(panelClass, panel, "Y", y);
  Set_Property(panelClass, panel, "Width", w);
  Set_Property(panelClass, panel, "Height", h);
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(panelClass, panel, "BackgroundColor", col);
  Set_Property(panelClass, panel, "BackgroundVisibility", true);
  Set_Property(panelClass, panel, "BackgroundOpacity", 1.0f);
  Set_Property(panelClass, panel, "BackgroundStyle", 1);
  Widget_Append_Child(parent, panel);
  return panel;
}

MonoObject *create_ui2_label(MonoObject *parent, const char *name, float x,
                             float y, float w, float h, const char *text,
                             int font_size, int font_weight, float r, float g,
                             float b, float a) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *dom = current_domain();
  if (!parent || !pui || !dom || !mono_string_new)
    return nullptr;
  MonoClass *labelClass = mono_class_from_name(pui, kUi2Ns, "Label");
  if (!labelClass)
    return nullptr;
  MonoObject *lbl = New_Object(labelClass);
  if (!lbl)
    return nullptr;
  mono_runtime_object_init(lbl);
  if (name)
    Set_Property(labelClass, lbl, "Name", mono_string_new(dom, name));
  Set_Property(labelClass, lbl, "X", x);
  Set_Property(labelClass, lbl, "Y", y);
  Set_Property(labelClass, lbl, "Width", w);
  Set_Property(labelClass, lbl, "Height", h);
  if (MonoObject *font = CreateUIFont(font_size, /*style=*/0, font_weight))
    Set_Property_Invoke(labelClass, lbl, "Font", font);
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(labelClass, lbl, "TextColor", col);
  Set_Property(labelClass, lbl, "Text", mono_string_new(dom, text ? text : ""));
  Set_Property(labelClass, lbl, "EnableThemedTextShadow", true);
  Widget_Append_Child(parent, lbl);
  return lbl;
}

void set_ui2_label_text(MonoObject *lbl, const std::string &text) {
  MonoDomain *dom = current_domain();
  auto &th = ensure_thunks();
  if (!lbl || !dom || !mono_string_new || !th.label_text)
    return;
  MonoString *ms = mono_string_new(dom, text.c_str());
  if (ms)
    th.label_text(lbl, ms);
}

void set_ui2_panel_color(MonoObject *panel, float r, float g, float b,
                         float a) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!panel || !pui)
    return;
  MonoClass *panelClass = mono_class_from_name(pui, kUi2Ns, "Panel");
  if (!panelClass)
    return;
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(panelClass, panel, "BackgroundColor", col);
}

void set_ui2_label_color(MonoObject *lbl, float r, float g, float b, float a) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!lbl || !pui)
    return;
  MonoClass *labelClass = mono_class_from_name(pui, kUi2Ns, "Label");
  if (!labelClass)
    return;
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(labelClass, lbl, "TextColor", col);
}

// ---------------------------------------------------------------------------
// Async Action Worker (settings_commit & daemon IPC off the UI thread)
// ---------------------------------------------------------------------------

std::mutex g_action_mu;
std::deque<RowAction> g_bg_actions;
std::deque<RowAction> g_ui_actions;
std::atomic<bool> g_worker_started{false};
std::atomic<bool> g_worker_stop{false};
pthread_t g_worker_thread{};

void execute_bg_action(RowAction act) {
  if (act == RowAction::ToggleBgmMute) {
    const bool next = !max::shellui::audio::is_bgm_mute_locked();
    max::shellui::audio::set_bgm_mute_locked(next);
    return;
  }
  if (act == RowAction::KillRunningGame) {
    max_bigapp_process_t proc{};
    if (max_resolve_running_bigapp(&proc) == 0 && proc.pid > 1) {
      IPC_Client::get_instance(false).force_kill_pid(proc.pid);
    }
    return;
  }
  if (act == RowAction::AccentAmber) {
    (void)toolbox_hero::set_accent("amber");
    return;
  }
  if (act == RowAction::AccentPs5) {
    (void)toolbox_hero::set_accent("ps5");
    return;
  }
  if (act == RowAction::AccentEmerald) {
    (void)toolbox_hero::set_accent("emerald");
    return;
  }
  if (act == RowAction::AccentCrimson) {
    (void)toolbox_hero::set_accent("crimson");
    return;
  }
  if (act == RowAction::AccentCyan) {
    (void)toolbox_hero::set_accent("cyan");
    return;
  }

  const max::Settings baseline = shellui_settings();
  max::Settings pending = baseline;
  switch (act) {
  case RowAction::ToggleOverlay:
    pending.overlay_enabled = !pending.overlay_enabled;
    break;
  case RowAction::ToggleFps:
    pending.overlay_fps = !pending.overlay_fps;
    break;
  case RowAction::ToggleFan:
    pending.enable_fan_speed = !pending.enable_fan_speed;
    break;
  case RowAction::ToggleFanCurve:
    pending.fan_curve_enabled = !pending.fan_curve_enabled;
    break;
  case RowAction::Toggle120Hz:
    pending.force_120hz = !pending.force_120hz;
    break;
  case RowAction::ToggleSvcFtp:
    pending.svc_ftpsrv = !pending.svc_ftpsrv;
    break;
  case RowAction::ToggleSvcKlog:
    pending.klog_server_enabled = !pending.klog_server_enabled;
    break;
  case RowAction::ToggleSvcBin:
    pending.svc_binsrv = !pending.svc_binsrv;
    break;
  case RowAction::ToggleSvcSh:
    pending.svc_shsrv = !pending.svc_shsrv;
    break;
  case RowAction::ToggleSvcGdb:
    pending.svc_gdbsrv = !pending.svc_gdbsrv;
    break;
  case RowAction::ToggleSvcRpc:
    pending.svc_rpcsrv = !pending.svc_rpcsrv;
    break;
  default:
    return;
  }
  (void)settings_commit(baseline, pending);
}

void *action_worker_main(void *) {
  while (!g_worker_stop.load(std::memory_order_acquire)) {
    RowAction act = RowAction::None;
    {
      std::lock_guard<std::mutex> lk(g_action_mu);
      if (!g_bg_actions.empty()) {
        act = g_bg_actions.front();
        g_bg_actions.pop_front();
      }
    }
    if (act != RowAction::None) {
      execute_bg_action(act);
    } else {
      ::usleep(40000);
    }
  }
  return nullptr;
}

void ensure_worker_started() {
  bool expected = false;
  if (!g_worker_started.compare_exchange_strong(expected, true,
                                                std::memory_order_acq_rel)) {
    return;
  }
  g_worker_stop.store(false, std::memory_order_release);
  if (pthread_create(&g_worker_thread, nullptr, action_worker_main, nullptr) !=
      0) {
    g_worker_started.store(false, std::memory_order_release);
  }
}

void enqueue_action(RowAction act) {
  if (act == RowAction::None)
    return;
  if (act == RowAction::OpenToolbox || act == RowAction::OpenCheats ||
      act == RowAction::OpenMusicFocus || act == RowAction::OpenHomeHub) {
    std::lock_guard<std::mutex> lk(g_action_mu);
    g_ui_actions.push_back(act);
    return;
  }
  ensure_worker_started();
  std::lock_guard<std::mutex> lk(g_action_mu);
  g_bg_actions.push_back(act);
}

// ---------------------------------------------------------------------------
// Drawer Visual State & Widget Tree
// ---------------------------------------------------------------------------

struct DrawerWidgets {
  bool built = false;
  float screen_w = 1920.0f;
  float screen_h = 1080.0f;
  float anim_t = 0.0f; // 0 = closed, 1 = fully open
  int telemetry_frames = 0;

  MonoObject *scrim = nullptr;
  uint32_t scrim_h = 0;
  MonoObject *drawer = nullptr;
  uint32_t drawer_h = 0;
  MonoObject *accent_rail = nullptr;
  uint32_t accent_rail_h = 0;
  MonoObject *telemetry_lbl = nullptr;
  uint32_t telemetry_h = 0;
  MonoObject *webui_lbl = nullptr;
  uint32_t webui_h = 0;

  MonoObject *tab_bg[kTabCount]{};
  uint32_t tab_bg_h[kTabCount]{};
  MonoObject *tab_lbl[kTabCount]{};
  uint32_t tab_lbl_h[kTabCount]{};

  MonoObject *row_bg[kMaxRows]{};
  uint32_t row_bg_h[kMaxRows]{};
  MonoObject *row_rail[kMaxRows]{};
  uint32_t row_rail_h[kMaxRows]{};
  MonoObject *row_title[kMaxRows]{};
  uint32_t row_title_h[kMaxRows]{};
  MonoObject *row_badge[kMaxRows]{};
  uint32_t row_badge_h[kMaxRows]{};
};

std::atomic<bool> g_open{false};
std::atomic<int> g_tab{0};
std::atomic<int> g_row{0};
std::atomic<bool> g_ui_dirty{true};
DrawerWidgets g_w{};

void destroy_widgets() {
  auto &th = ensure_thunks();
  if (g_w.drawer && th.widget_remove)
    th.widget_remove(g_w.drawer);
  if (g_w.scrim && th.widget_remove)
    th.widget_remove(g_w.scrim);

  unpin_obj(g_w.scrim_h, g_w.scrim);
  unpin_obj(g_w.drawer_h, g_w.drawer);
  unpin_obj(g_w.accent_rail_h, g_w.accent_rail);
  unpin_obj(g_w.telemetry_h, g_w.telemetry_lbl);
  unpin_obj(g_w.webui_h, g_w.webui_lbl);
  for (int i = 0; i < kTabCount; ++i) {
    unpin_obj(g_w.tab_bg_h[i], g_w.tab_bg[i]);
    unpin_obj(g_w.tab_lbl_h[i], g_w.tab_lbl[i]);
  }
  for (int i = 0; i < kMaxRows; ++i) {
    unpin_obj(g_w.row_bg_h[i], g_w.row_bg[i]);
    unpin_obj(g_w.row_rail_h[i], g_w.row_rail[i]);
    unpin_obj(g_w.row_title_h[i], g_w.row_title[i]);
    unpin_obj(g_w.row_badge_h[i], g_w.row_badge[i]);
  }
  g_w = DrawerWidgets{};
}

bool eval_toggle_state(RowAction act, const max::Settings &cfg,
                       const std::string &accent) {
  switch (act) {
  case RowAction::ToggleOverlay:
    return cfg.overlay_enabled;
  case RowAction::ToggleFps:
    return cfg.overlay_fps;
  case RowAction::ToggleFan:
    return cfg.enable_fan_speed;
  case RowAction::ToggleFanCurve:
    return cfg.fan_curve_enabled;
  case RowAction::Toggle120Hz:
    return cfg.force_120hz;
  case RowAction::ToggleBgmMute:
    return max::shellui::audio::is_bgm_mute_locked();
  case RowAction::ToggleSvcFtp:
    return cfg.svc_ftpsrv;
  case RowAction::ToggleSvcKlog:
    return cfg.klog_server_enabled;
  case RowAction::ToggleSvcBin:
    return cfg.svc_binsrv;
  case RowAction::ToggleSvcSh:
    return cfg.svc_shsrv;
  case RowAction::ToggleSvcGdb:
    return cfg.svc_gdbsrv;
  case RowAction::ToggleSvcRpc:
    return cfg.svc_rpcsrv;
  case RowAction::AccentAmber:
    return accent == "amber";
  case RowAction::AccentPs5:
    return accent == "ps5";
  case RowAction::AccentEmerald:
    return accent == "emerald";
  case RowAction::AccentCrimson:
    return accent == "crimson";
  case RowAction::AccentCyan:
    return accent == "cyan" || accent == "ice";
  default:
    return false;
  }
}

void build_widgets() {
  MonoObject *root = find_root_widget();
  if (!root)
    return;

  float sw = 1920.0f, sh = 1080.0f;
  resolve_root_dimensions(root, &sw, &sh);
  g_w.screen_w = sw;
  g_w.screen_h = sh;
  const float drawer_h = sh - (2.0f * kMarginY);

  const auto snap = toolbox_hero::get_telemetry_summary(true);
  const auto acc = accent_rgb_for_name(snap.accent);

  // Backdrop scrim
  g_w.scrim = create_ui2_panel(root, "id_max_qdrawer_scrim", 0.0f, 0.0f, sw, sh,
                               0.02f, 0.03f, 0.05f, 0.56f);
  g_w.scrim_h = pin_obj(g_w.scrim);

  // Main Obsidian Glass Drawer (starts off-screen right, slides in smoothly)
  g_w.drawer = create_ui2_panel(root, "id_max_qdrawer_card", sw, kMarginY,
                                kDrawerW, drawer_h, 0.04f, 0.05f, 0.07f, 0.94f);
  g_w.drawer_h = pin_obj(g_w.drawer);
  if (!g_w.drawer) {
    destroy_widgets();
    return;
  }

  // Left 4px accent spine + top specular hairline
  g_w.accent_rail = create_ui2_panel(g_w.drawer, "id_max_qdrawer_rail", 0.0f,
                                     0.0f, 4.0f, drawer_h, acc.r, acc.g, acc.b,
                                     0.98f);
  g_w.accent_rail_h = pin_obj(g_w.accent_rail);
  (void)create_ui2_panel(g_w.drawer, "id_max_qdrawer_rim", 4.0f, 0.0f,
                         kDrawerW - 4.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.16f);

  // Header brand + version
  (void)create_ui2_label(g_w.drawer, "id_max_qdrawer_brand", 28.0f, 24.0f,
                         300.0f, 38.0f, "MaxHEN Quick Deck", 26, 800, 0.97f,
                         0.98f, 0.99f, 1.0f);
  (void)create_ui2_label(g_w.drawer, "id_max_qdrawer_ver", 380.0f, 30.0f,
                         150.0f, 28.0f, MAXHEN_VERSION, 18, 600, acc.r, acc.g,
                         acc.b, 0.95f);

  // Live Telemetry Strip Panel
  MonoObject *tele_card = create_ui2_panel(g_w.drawer, "id_max_qdrawer_tele",
                                           24.0f, 76.0f, kDrawerW - 48.0f,
                                           74.0f, 0.07f, 0.09f, 0.13f, 0.92f);
  if (tele_card) {
    g_w.telemetry_lbl =
        create_ui2_label(tele_card, "id_max_qdrawer_tele_val", 16.0f, 10.0f,
                         kDrawerW - 80.0f, 28.0f, "Sampling hardware...", 19,
                         700, 0.97f, 0.98f, 0.99f, 1.0f);
    g_w.telemetry_h = pin_obj(g_w.telemetry_lbl);
    g_w.webui_lbl =
        create_ui2_label(tele_card, "id_max_qdrawer_webui_val", 16.0f, 40.0f,
                         kDrawerW - 80.0f, 24.0f, "Web Studio :9080", 16, 500,
                         0.58f, 0.64f, 0.72f, 0.92f);
    g_w.webui_h = pin_obj(g_w.webui_lbl);
  }

  // 4 L1/R1 Tab Pills
  const float tab_w = (kDrawerW - 48.0f - (3.0f * 8.0f)) / 4.0f;
  for (int i = 0; i < kTabCount; ++i) {
    const float tx = 24.0f + static_cast<float>(i) * (tab_w + 8.0f);
    g_w.tab_bg[i] =
        create_ui2_panel(g_w.drawer, nullptr, tx, 168.0f, tab_w, 40.0f, 0.07f,
                         0.09f, 0.13f, 0.88f);
    g_w.tab_bg_h[i] = pin_obj(g_w.tab_bg[i]);
    g_w.tab_lbl[i] = create_ui2_label(g_w.tab_bg[i], nullptr, 12.0f, 8.0f,
                                      tab_w - 24.0f, 26.0f, kTabTitles[i], 18,
                                      700, 0.75f, 0.80f, 0.88f, 0.95f);
    g_w.tab_lbl_h[i] = pin_obj(g_w.tab_lbl[i]);
  }

  // 6 Action Rows
  for (int i = 0; i < kMaxRows; ++i) {
    const float ry = 228.0f + static_cast<float>(i) * 96.0f;
    g_w.row_bg[i] = create_ui2_panel(g_w.drawer, nullptr, 24.0f, ry,
                                     kDrawerW - 48.0f, 82.0f, 0.07f, 0.09f,
                                     0.13f, 0.88f);
    g_w.row_bg_h[i] = pin_obj(g_w.row_bg[i]);

    g_w.row_rail[i] = create_ui2_panel(g_w.row_bg[i], nullptr, 0.0f, 12.0f,
                                       4.0f, 58.0f, acc.r, acc.g, acc.b, 0.0f);
    g_w.row_rail_h[i] = pin_obj(g_w.row_rail[i]);

    g_w.row_title[i] = create_ui2_label(g_w.row_bg[i], nullptr, 20.0f, 24.0f,
                                        360.0f, 34.0f, "", 20, 600, 0.96f,
                                        0.98f, 0.99f, 1.0f);
    g_w.row_title_h[i] = pin_obj(g_w.row_title[i]);

    g_w.row_badge[i] = create_ui2_label(g_w.row_bg[i], nullptr, 396.0f, 24.0f,
                                        100.0f, 34.0f, "", 18, 700, 0.58f,
                                        0.64f, 0.72f, 0.95f);
    g_w.row_badge_h[i] = pin_obj(g_w.row_badge[i]);
  }

  // Footer Controller Legend
  (void)create_ui2_label(g_w.drawer, "id_max_qdrawer_footer", 26.0f,
                         drawer_h - 46.0f, kDrawerW - 52.0f, 28.0f,
                         "L1 / R1 Tabs    D-Pad Select    X Toggle    O Close",
                         16, 500, 0.58f, 0.64f, 0.72f, 0.90f);

  g_w.built = true;
  g_w.anim_t = 0.0f;
  g_ui_dirty.store(true, std::memory_order_release);
}

void refresh_drawer_contents() {
  if (!g_w.built)
    return;

  const auto snap = toolbox_hero::get_telemetry_summary(true);
  const auto acc = accent_rgb_for_name(snap.accent);
  const max::Settings cfg = shellui_settings();
  const int tab = std::clamp(g_tab.load(std::memory_order_relaxed), 0, kTabCount - 1);
  const int count = row_count_for_tab(tab);
  const int sel = std::clamp(g_row.load(std::memory_order_relaxed), 0,
                             std::max(0, count - 1));

  if (g_w.accent_rail)
    set_ui2_panel_color(g_w.accent_rail, acc.r, acc.g, acc.b, 0.98f);

  if (g_w.telemetry_lbl) {
    char tbuf[128];
    const int cpu = snap.cpu_temp > 0 ? snap.cpu_temp : 0;
    const int soc = snap.soc_temp > 0 ? snap.soc_temp : 0;
    const int fan = snap.fan_pct >= 0 ? snap.fan_pct : 0;
    if (snap.ram_total_mb > 0 && snap.ram_used_mb >= 0) {
      std::snprintf(tbuf, sizeof(tbuf),
                    "CPU %d°C   SoC %d°C   Fan %d%%   RAM %.1fG", cpu, soc,
                    fan, static_cast<double>(snap.ram_used_mb) / 1024.0);
    } else {
      std::snprintf(tbuf, sizeof(tbuf), "CPU %d°C   SoC %d°C   Fan %d%%", cpu,
                    soc, fan);
    }
    set_ui2_label_text(g_w.telemetry_lbl, tbuf);
  }
  if (g_w.webui_lbl) {
    const std::string line =
        (snap.ip_text == "Offline" || snap.ip_text.empty())
            ? (snap.fw_text + "   Web Studio offline")
            : (snap.fw_text + "   http://" + snap.ip_text + ":9080");
    set_ui2_label_text(g_w.webui_lbl, line);
  }

  for (int i = 0; i < kTabCount; ++i) {
    const bool active = (i == tab);
    if (g_w.tab_bg[i]) {
      if (active)
        set_ui2_panel_color(g_w.tab_bg[i], acc.r, acc.g, acc.b, 0.24f);
      else
        set_ui2_panel_color(g_w.tab_bg[i], 0.07f, 0.09f, 0.13f, 0.85f);
    }
    if (g_w.tab_lbl[i]) {
      if (active)
        set_ui2_label_color(g_w.tab_lbl[i], acc.r, acc.g, acc.b, 1.0f);
      else
        set_ui2_label_color(g_w.tab_lbl[i], 0.65f, 0.71f, 0.80f, 0.90f);
    }
  }

  for (int i = 0; i < kMaxRows; ++i) {
    const bool visible = (i < count);
    const bool focused = visible && (i == sel);
    if (g_w.row_bg[i]) {
      if (!visible)
        set_ui2_panel_color(g_w.row_bg[i], 0.0f, 0.0f, 0.0f, 0.0f);
      else if (focused)
        set_ui2_panel_color(g_w.row_bg[i], 0.11f, 0.14f, 0.20f, 0.96f);
      else
        set_ui2_panel_color(g_w.row_bg[i], 0.07f, 0.09f, 0.13f, 0.86f);
    }
    if (g_w.row_rail[i]) {
      set_ui2_panel_color(g_w.row_rail[i], acc.r, acc.g, acc.b,
                          focused ? 1.0f : 0.0f);
    }
    if (!visible) {
      set_ui2_label_text(g_w.row_title[i], "");
      set_ui2_label_text(g_w.row_badge[i], "");
      continue;
    }

    const RowSpec &spec = kTabRows[tab][i];
    set_ui2_label_text(g_w.row_title[i], spec.label);
    if (spec.is_toggle) {
      const bool on = eval_toggle_state(spec.action, cfg, snap.accent);
      set_ui2_label_text(g_w.row_badge[i], on ? "ON" : "OFF");
      if (on)
        set_ui2_label_color(g_w.row_badge[i], 0.20f, 0.83f, 0.60f, 1.0f);
      else
        set_ui2_label_color(g_w.row_badge[i], 0.58f, 0.64f, 0.72f, 0.85f);
    } else {
      set_ui2_label_text(g_w.row_badge[i], "Open");
      set_ui2_label_color(g_w.row_badge[i], acc.r, acc.g, acc.b, 0.95f);
    }
  }
}

void dispatch_pending_ui_actions() {
  std::deque<RowAction> local;
  {
    std::lock_guard<std::mutex> lk(g_action_mu);
    local.swap(g_ui_actions);
  }
  for (RowAction act : local) {
    close();
    if (act == RowAction::OpenToolbox) {
      GoToURI(shellui_debug_settings_toolbox_uri());
    } else if (act == RowAction::OpenCheats) {
      GoToURI("MaxHEN?Cheats");
    } else if (act == RowAction::OpenMusicFocus) {
      GoToURI("MaxHEN?MusicFocus");
    } else if (act == RowAction::OpenHomeHub) {
#if defined(PS5) || defined(__PROSPERO__)
      if (!max::shellui::folders::open_rnps_hub()) {
        GoToURI(shellui_debug_settings_toolbox_uri());
      }
#else
      GoToURI(shellui_debug_settings_toolbox_uri());
#endif
    }
  }
}

} // namespace

bool is_open() { return g_open.load(std::memory_order_acquire); }

void open() {
  g_open.store(true, std::memory_order_release);
  g_ui_dirty.store(true, std::memory_order_release);
}

void close() {
  g_open.store(false, std::memory_order_release);
}

void toggle() {
  if (is_open())
    close();
  else
    open();
}

bool consume_gamepad(const GamePadData &pad) {
  if (!is_open())
    return false;

  static uint32_t prev_buttons = 0;
  static auto last_nav = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  const uint32_t cur = pad.Buttons;
  const uint32_t edge = cur & ~prev_buttons;
  prev_buttons = cur;

  const bool repeat_ok =
      std::chrono::duration_cast<std::chrono::milliseconds>(now - last_nav)
          .count() >= 180;

  if (edge & (Circle | Back)) {
    close();
    return true;
  }

  if (edge & L1) {
    int t = g_tab.load(std::memory_order_relaxed) - 1;
    if (t < 0)
      t = kTabCount - 1;
    g_tab.store(t, std::memory_order_relaxed);
    g_row.store(0, std::memory_order_relaxed);
    g_ui_dirty.store(true, std::memory_order_release);
    return true;
  }
  if (edge & R1) {
    int t = (g_tab.load(std::memory_order_relaxed) + 1) % kTabCount;
    g_tab.store(t, std::memory_order_relaxed);
    g_row.store(0, std::memory_order_relaxed);
    g_ui_dirty.store(true, std::memory_order_release);
    return true;
  }

  const int tab = std::clamp(g_tab.load(std::memory_order_relaxed), 0, kTabCount - 1);
  const int count = row_count_for_tab(tab);
  if (count > 0) {
    const bool up_press = (edge & Up) || (repeat_ok && pad.AnalogLeftY < -0.65f);
    const bool down_press =
        (edge & Down) || (repeat_ok && pad.AnalogLeftY > 0.65f);
    if (up_press) {
      int r = g_row.load(std::memory_order_relaxed) - 1;
      if (r < 0)
        r = count - 1;
      g_row.store(r, std::memory_order_relaxed);
      g_ui_dirty.store(true, std::memory_order_release);
      last_nav = now;
      return true;
    }
    if (down_press) {
      int r = (g_row.load(std::memory_order_relaxed) + 1) % count;
      g_row.store(r, std::memory_order_relaxed);
      g_ui_dirty.store(true, std::memory_order_release);
      last_nav = now;
      return true;
    }
    if (edge & (Cross | Enter)) {
      const int r = std::clamp(g_row.load(std::memory_order_relaxed), 0, count - 1);
      enqueue_action(kTabRows[tab][r].action);
      g_ui_dirty.store(true, std::memory_order_release);
      return true;
    }
  }

  return true;
}

void tick_on_render(bool vr_hidden) {
  dispatch_pending_ui_actions();

  if (vr_hidden) {
    if (g_w.built)
      destroy_widgets();
    return;
  }

  const bool want_open = is_open();
  if (!want_open && !g_w.built)
    return;

  if (want_open && !g_w.built)
    build_widgets();
  if (!g_w.built)
    return;

  // 60fps smooth cubic-out slide animation (~140ms)
  constexpr float kStep = 1.0f / 9.0f;
  if (want_open)
    g_w.anim_t = std::min(1.0f, g_w.anim_t + kStep);
  else
    g_w.anim_t = std::max(0.0f, g_w.anim_t - kStep);

  if (!want_open && g_w.anim_t <= 0.001f) {
    destroy_widgets();
    return;
  }

  const float eased = 1.0f - std::pow(1.0f - g_w.anim_t, 3.0f);
  const float target_x = g_w.screen_w - kDrawerW - kMarginRight;
  const float cur_x = g_w.screen_w + (target_x - g_w.screen_w) * eased;

  auto &th = ensure_thunks();
  if (g_w.drawer && th.panel_x)
    th.panel_x(g_w.drawer, cur_x);
  if (g_w.scrim && th.panel_bg_opacity)
    th.panel_bg_opacity(g_w.scrim, eased);

  if (++g_w.telemetry_frames >= 45 ||
      g_ui_dirty.exchange(false, std::memory_order_acq_rel)) {
    g_w.telemetry_frames = 0;
    refresh_drawer_contents();
  }
}

void teardown() {
  g_open.store(false, std::memory_order_release);
  if (g_worker_started.exchange(false, std::memory_order_acq_rel)) {
    g_worker_stop.store(true, std::memory_order_release);
    pthread_join(g_worker_thread, nullptr);
  }
  destroy_widgets();
}

} // namespace max::shellui::quick_drawer
