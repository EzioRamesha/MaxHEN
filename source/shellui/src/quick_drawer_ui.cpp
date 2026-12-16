/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Phase 2: Native PUI UI2 In-Game Quick-Access Side Drawer ("Obsidian Atelier").
 *
 * Renders directly onto the Game ContainerScene RootWidget (respecting
 * safe-area overscan insets) so it works over live gameplay as well as HomeUI.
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
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <netinet/in.h>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

bool resolve_root_dimensions(MonoObject *root, float *screen_w,
                             float *screen_h);

namespace max::shellui::quick_drawer {
namespace {

constexpr const char *kUi2Ns = "Sce.PlayStation.PUI.UI2";
constexpr int kTabCount = 4;
constexpr int kMaxRows = 6;
constexpr float kDrawerW = 560.0f;

constexpr const char *kTabTitles[kTabCount] = {"Live", "Servers", "Tools",
                                               "Theme"};

enum class ActionKind : uint8_t {
  None = 0,
  BoolSetting,
  BgmMute,
  AccentPreset,
  KillGame,
  AutoUpdateHen,
  UiNavigate,
};

enum class UiTarget : uint8_t {
  None = 0,
  Toolbox,
  Cheats,
  MusicFocus,
  HomeHub,
};

struct RowSpec {
  const char *label = nullptr;
  ActionKind kind = ActionKind::None;
  bool max::Settings::*setting_field = nullptr;
  const char *accent_key = nullptr;
  UiTarget ui_target = UiTarget::None;
};

constexpr RowSpec kTabRows[kTabCount][kMaxRows] = {
    // Tab 0: Live
    {
        {"Performance Overlay", ActionKind::BoolSetting,
         &max::Settings::overlay_enabled, nullptr, UiTarget::None},
        {"FPS Counter", ActionKind::BoolSetting, &max::Settings::overlay_fps,
         nullptr, UiTarget::None},
        {"Custom Fan Control", ActionKind::BoolSetting,
         &max::Settings::enable_fan_speed, nullptr, UiTarget::None},
        {"Dynamic Fan Curve", ActionKind::BoolSetting,
         &max::Settings::fan_curve_enabled, nullptr, UiTarget::None},
        {"Force 120Hz Output", ActionKind::BoolSetting,
         &max::Settings::force_120hz, nullptr, UiTarget::None},
        {"Mute 8-ch Home/Game BGM", ActionKind::BgmMute, nullptr, nullptr,
         UiTarget::None},
    },
    // Tab 1: Servers
    {
        {"FTP Server (ftpsrv :2121)", ActionKind::BoolSetting,
         &max::Settings::svc_ftpsrv, nullptr, UiTarget::None},
        {"Klog Server (klogsrv :3232)", ActionKind::BoolSetting,
         &max::Settings::klog_server_enabled, nullptr, UiTarget::None},
        {"BIN/ELF Loader (:9090)", ActionKind::BoolSetting,
         &max::Settings::svc_binsrv, nullptr, UiTarget::None},
        {"Shell Server (shsrv :2323)", ActionKind::BoolSetting,
         &max::Settings::svc_shsrv, nullptr, UiTarget::None},
        {"GDB Server (gdbsrv :2159)", ActionKind::BoolSetting,
         &max::Settings::svc_gdbsrv, nullptr, UiTarget::None},
        {"RPC Server (rpcsrv :733)", ActionKind::BoolSetting,
         &max::Settings::svc_rpcsrv, nullptr, UiTarget::None},
    },
    // Tab 2: Tools
    {
        {"Open Full MaxHEN Toolbox", ActionKind::UiNavigate, nullptr, nullptr,
         UiTarget::Toolbox},
        {"Browse Game Cheats", ActionKind::UiNavigate, nullptr, nullptr,
         UiTarget::Cheats},
        {"Music Focus Mode", ActionKind::UiNavigate, nullptr, nullptr,
         UiTarget::MusicFocus},
        {"HomeUI MaxHEN Hub (RNPS)", ActionKind::UiNavigate, nullptr, nullptr,
         UiTarget::HomeHub},
        {"Auto-Update MaxHEN (GitHub)", ActionKind::AutoUpdateHen, nullptr,
         nullptr, UiTarget::None},
        {"Kill Foreground Game", ActionKind::KillGame, nullptr, nullptr,
         UiTarget::None},
    },
    // Tab 3: Theme
    {
        {"Sunset Magenta & Gold (Default)", ActionKind::AccentPreset, nullptr,
         "sunset", UiTarget::None},
        {"Aero Prism (Bright Glass)", ActionKind::AccentPreset, nullptr, "aero",
         UiTarget::None},
        {"Aurora Neon", ActionKind::AccentPreset, nullptr, "aurora",
         UiTarget::None},
        {"Emerald Oasis", ActionKind::AccentPreset, nullptr, "emerald",
         UiTarget::None},
        {"Crimson Pulse", ActionKind::AccentPreset, nullptr, "crimson",
         UiTarget::None},
        {"Obsidian Gold (Dark)", ActionKind::AccentPreset, nullptr, "obsidian",
         UiTarget::None},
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

struct Ui2Thunks {
  using SetFloatFn = void (*)(MonoObject *, float);
  using SetStringFn = void (*)(MonoObject *, MonoString *);
  using RemoveFn = void (*)(MonoObject *);

  MonoImage *bound_pui = nullptr;
  MonoClass *panel_cls = nullptr;
  MonoClass *label_cls = nullptr;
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
  if (!g_thunks.panel_cls) {
    g_thunks.panel_cls = mono_class_from_name(pui, kUi2Ns, "Panel");
    g_thunks.panel_x =
        compile_setter<Ui2Thunks::SetFloatFn>(g_thunks.panel_cls, "X");
    g_thunks.panel_bg_opacity = compile_setter<Ui2Thunks::SetFloatFn>(
        g_thunks.panel_cls, "BackgroundOpacity");
  }
  if (!g_thunks.label_cls) {
    g_thunks.label_cls = mono_class_from_name(pui, kUi2Ns, "Label");
    g_thunks.label_text =
        compile_setter<Ui2Thunks::SetStringFn>(g_thunks.label_cls, "Text");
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

struct PinnedWidget {
  MonoObject *obj = nullptr;
  uint32_t handle = 0;

  void pin(MonoObject *w) {
    reset();
    obj = w;
    if (w && mono_gchandle_new)
      handle = mono_gchandle_new(w, /*pinned=*/1);
  }
  void reset() {
    if (handle && mono_gchandle_free)
      mono_gchandle_free(handle);
    handle = 0;
    obj = nullptr;
  }
};

MonoObject *create_ui2_panel(MonoObject *parent, const char *name, float x,
                             float y, float w, float h, float r, float g,
                             float b, float a) {
  auto &th = ensure_thunks();
  MonoDomain *dom = current_domain();
  if (!parent || !th.panel_cls || !dom || !mono_string_new)
    return nullptr;
  MonoObject *panel = New_Object(th.panel_cls);
  if (!panel)
    return nullptr;
  mono_runtime_object_init(panel);
  if (name)
    Set_Property(th.panel_cls, panel, "Name", mono_string_new(dom, name));
  Set_Property(th.panel_cls, panel, "X", x);
  Set_Property(th.panel_cls, panel, "Y", y);
  Set_Property(th.panel_cls, panel, "Width", w);
  Set_Property(th.panel_cls, panel, "Height", h);
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(th.panel_cls, panel, "BackgroundColor", col);
  Set_Property(th.panel_cls, panel, "BackgroundVisibility", true);
  Set_Property(th.panel_cls, panel, "BackgroundOpacity", 1.0f);
  Set_Property(th.panel_cls, panel, "BackgroundStyle", 1);
  Widget_Append_Child(parent, panel);
  return panel;
}

MonoObject *create_ui2_label(MonoObject *parent, const char *name, float x,
                             float y, float w, float h, const char *text,
                             int font_size, int font_weight, float r, float g,
                             float b, float a) {
  auto &th = ensure_thunks();
  MonoDomain *dom = current_domain();
  if (!parent || !th.label_cls || !dom || !mono_string_new)
    return nullptr;
  MonoObject *lbl = New_Object(th.label_cls);
  if (!lbl)
    return nullptr;
  mono_runtime_object_init(lbl);
  if (name)
    Set_Property(th.label_cls, lbl, "Name", mono_string_new(dom, name));
  Set_Property(th.label_cls, lbl, "X", x);
  Set_Property(th.label_cls, lbl, "Y", y);
  Set_Property(th.label_cls, lbl, "Width", w);
  Set_Property(th.label_cls, lbl, "Height", h);
  if (MonoObject *font = CreateUIFont(font_size, /*style=*/0, font_weight))
    Set_Property_Invoke(th.label_cls, lbl, "Font", font);
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(th.label_cls, lbl, "TextColor", col);
  Set_Property(th.label_cls, lbl, "Text",
               mono_string_new(dom, text ? text : ""));
  Set_Property(th.label_cls, lbl, "EnableThemedTextShadow", true);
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
  auto &th = ensure_thunks();
  if (!panel || !th.panel_cls)
    return;
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(th.panel_cls, panel, "BackgroundColor", col);
}

void set_ui2_label_color(MonoObject *lbl, float r, float g, float b, float a) {
  auto &th = ensure_thunks();
  if (!lbl || !th.label_cls)
    return;
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    Set_Property_Invoke(th.label_cls, lbl, "TextColor", col);
}

// ---------------------------------------------------------------------------
// Async Action Worker (settings_commit & daemon IPC off the UI thread)
// ---------------------------------------------------------------------------

std::mutex g_action_mu;
std::deque<RowSpec> g_bg_actions;
std::deque<UiTarget> g_ui_actions;
std::atomic<bool> g_worker_started{false};
std::atomic<bool> g_worker_stop{false};
pthread_t g_worker_thread{};

void execute_bg_action(const RowSpec &spec) {
  if (spec.kind == ActionKind::BoolSetting && spec.setting_field) {
    const max::Settings baseline = shellui_settings();
    max::Settings pending = baseline;
    pending.*(spec.setting_field) = !(pending.*(spec.setting_field));
    (void)settings_commit(baseline, pending);
    return;
  }
  if (spec.kind == ActionKind::BgmMute) {
    const bool next = !max::shellui::audio::is_bgm_mute_locked();
    max::shellui::audio::set_bgm_mute_locked(next);
    return;
  }
  if (spec.kind == ActionKind::AccentPreset && spec.accent_key) {
    (void)toolbox_hero::set_accent(spec.accent_key);
    return;
  }
  if (spec.kind == ActionKind::KillGame) {
    max_bigapp_process_t proc{};
    if (max_resolve_running_bigapp(&proc) == 0 && proc.pid > 1) {
      IPC_Client::get_instance(false).force_kill_pid(proc.pid);
    }
    return;
  }
  if (spec.kind == ActionKind::AutoUpdateHen) {
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
      return;
    struct timeval tv {
      15, 0
    };
    (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9080);
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) ==
        0) {
      static constexpr const char kReq[] =
          "POST /api/system/auto_update HTTP/1.1\r\n"
          "Host: 127.0.0.1:9080\r\n"
          "Content-Type: application/json\r\n"
          "Content-Length: 28\r\n"
          "Connection: close\r\n\r\n"
          "{\"apply\":true,\"force\":false}";
      (void)::send(s, kReq, sizeof(kReq) - 1, 0);
      char resp[512];
      (void)::recv(s, resp, sizeof(resp) - 1, 0);
    }
    ::close(s);
  }
}

void *action_worker_main(void *) {
  while (!g_worker_stop.load(std::memory_order_acquire)) {
    RowSpec spec{};
    {
      std::lock_guard<std::mutex> lk(g_action_mu);
      if (!g_bg_actions.empty()) {
        spec = g_bg_actions.front();
        g_bg_actions.pop_front();
      }
    }
    if (spec.kind != ActionKind::None) {
      execute_bg_action(spec);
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

void enqueue_action(const RowSpec &spec) {
  if (spec.kind == ActionKind::None)
    return;
  if (spec.kind == ActionKind::UiNavigate) {
    std::lock_guard<std::mutex> lk(g_action_mu);
    g_ui_actions.push_back(spec.ui_target);
    return;
  }
  ensure_worker_started();
  std::lock_guard<std::mutex> lk(g_action_mu);
  g_bg_actions.push_back(spec);
}

// ---------------------------------------------------------------------------
// Drawer Visual State & Widget Tree
// ---------------------------------------------------------------------------

struct DrawerWidgets {
  bool built = false;
  float screen_w = 1920.0f;
  float screen_h = 1080.0f;
  float safe_margin_x = 40.0f;
  float safe_margin_y = 48.0f;
  float anim_t = 0.0f;
  int telemetry_frames = 0;

  PinnedWidget scrim;
  PinnedWidget drawer;
  PinnedWidget accent_rail;
  PinnedWidget telemetry_lbl;
  PinnedWidget webui_lbl;
  PinnedWidget tab_bg[kTabCount];
  PinnedWidget tab_lbl[kTabCount];
  PinnedWidget row_bg[kMaxRows];
  PinnedWidget row_rail[kMaxRows];
  PinnedWidget row_title[kMaxRows];
  PinnedWidget row_badge[kMaxRows];

  std::string last_telemetry;
  std::string last_webui;
  std::string last_accent;
  int last_tab = -1;
  int last_sel = -1;
};

std::atomic<bool> g_open{false};
std::atomic<bool> g_reset_input_edge{false};
std::atomic<int> g_tab{0};
std::atomic<int> g_row{0};
std::atomic<bool> g_ui_dirty{true};
DrawerWidgets g_w{};

void destroy_widgets() {
  auto &th = ensure_thunks();
  if (g_w.drawer.obj && th.widget_remove)
    th.widget_remove(g_w.drawer.obj);
  if (g_w.scrim.obj && th.widget_remove)
    th.widget_remove(g_w.scrim.obj);

  g_w.scrim.reset();
  g_w.drawer.reset();
  g_w.accent_rail.reset();
  g_w.telemetry_lbl.reset();
  g_w.webui_lbl.reset();
  for (int i = 0; i < kTabCount; ++i) {
    g_w.tab_bg[i].reset();
    g_w.tab_lbl[i].reset();
  }
  for (int i = 0; i < kMaxRows; ++i) {
    g_w.row_bg[i].reset();
    g_w.row_rail[i].reset();
    g_w.row_title[i].reset();
    g_w.row_badge[i].reset();
  }
  g_w = DrawerWidgets{};
}

bool eval_toggle_state(const RowSpec &spec, const max::Settings &cfg,
                       const std::string &accent) {
  if (spec.kind == ActionKind::BoolSetting && spec.setting_field)
    return cfg.*(spec.setting_field);
  if (spec.kind == ActionKind::BgmMute)
    return max::shellui::audio::is_bgm_mute_locked();
  if (spec.kind == ActionKind::AccentPreset && spec.accent_key)
    return toolbox_hero::normalize_accent(accent) == spec.accent_key;
  return false;
}

bool is_toggle_row(const RowSpec &spec) {
  return spec.kind == ActionKind::BoolSetting ||
         spec.kind == ActionKind::BgmMute ||
         spec.kind == ActionKind::AccentPreset;
}

void build_widgets() {
  MonoObject *root = find_root_widget();
  if (!root)
    return;

  float sw = 1920.0f, sh = 1080.0f;
  resolve_root_dimensions(root, &sw, &sh);
  const float safe = shellui_safe_area_ratio();
  const float inset_x = std::max(36.0f, sw * (1.0f - safe) * 0.5f + 16.0f);
  const float inset_y = std::max(40.0f, sh * (1.0f - safe) * 0.5f + 16.0f);

  g_w.screen_w = sw;
  g_w.screen_h = sh;
  g_w.safe_margin_x = inset_x;
  g_w.safe_margin_y = inset_y;
  const float drawer_h = sh - (2.0f * inset_y);

  const auto snap = toolbox_hero::get_telemetry_summary(true);
  const auto acc = toolbox_hero::accent_rgb(snap.accent);

  g_w.scrim.pin(create_ui2_panel(root, "id_max_qdrawer_scrim", 0.0f, 0.0f, sw,
                                 sh, 0.02f, 0.03f, 0.05f, 0.56f));

  g_w.drawer.pin(create_ui2_panel(root, "id_max_qdrawer_card", sw, inset_y,
                                  kDrawerW, drawer_h, acc.card_r, acc.card_g,
                                  acc.card_b, 0.94f));
  if (!g_w.drawer.obj) {
    destroy_widgets();
    return;
  }

  g_w.accent_rail.pin(create_ui2_panel(g_w.drawer.obj, "id_max_qdrawer_rail",
                                       0.0f, 0.0f, 4.0f, drawer_h, acc.ar,
                                       acc.ag, acc.ab, 0.98f));
  (void)create_ui2_panel(g_w.drawer.obj, "id_max_qdrawer_rim", 4.0f, 0.0f,
                         kDrawerW - 4.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.16f);

  (void)create_ui2_label(g_w.drawer.obj, "id_max_qdrawer_brand", 28.0f, 24.0f,
                         300.0f, 38.0f, "MaxHEN Quick Deck", 26, 800, 0.97f,
                         0.98f, 0.99f, 1.0f);
  (void)create_ui2_label(g_w.drawer.obj, "id_max_qdrawer_ver", 380.0f, 30.0f,
                         150.0f, 28.0f, MAXHEN_VERSION, 18, 600, acc.ar, acc.ag,
                         acc.ab, 0.95f);

  MonoObject *tele_card = create_ui2_panel(g_w.drawer.obj, "id_max_qdrawer_tele",
                                           24.0f, 76.0f, kDrawerW - 48.0f,
                                           74.0f, 0.07f, 0.09f, 0.13f, 0.92f);
  if (tele_card) {
    g_w.telemetry_lbl.pin(
        create_ui2_label(tele_card, "id_max_qdrawer_tele_val", 16.0f, 10.0f,
                         kDrawerW - 80.0f, 28.0f, "Sampling hardware...", 19,
                         700, 0.97f, 0.98f, 0.99f, 1.0f));
    g_w.webui_lbl.pin(
        create_ui2_label(tele_card, "id_max_qdrawer_webui_val", 16.0f, 40.0f,
                         kDrawerW - 80.0f, 24.0f, "Web Studio :9080", 16, 500,
                         0.58f, 0.64f, 0.72f, 0.92f));
  }

  const float tab_w = (kDrawerW - 48.0f - (3.0f * 8.0f)) / 4.0f;
  for (int i = 0; i < kTabCount; ++i) {
    const float tx = 24.0f + static_cast<float>(i) * (tab_w + 8.0f);
    g_w.tab_bg[i].pin(create_ui2_panel(g_w.drawer.obj, nullptr, tx, 168.0f,
                                       tab_w, 40.0f, 0.07f, 0.09f, 0.13f,
                                       0.88f));
    g_w.tab_lbl[i].pin(create_ui2_label(g_w.tab_bg[i].obj, nullptr, 12.0f, 8.0f,
                                        tab_w - 24.0f, 26.0f, kTabTitles[i], 18,
                                        700, 0.75f, 0.80f, 0.88f, 0.95f));
  }

  for (int i = 0; i < kMaxRows; ++i) {
    const float ry = 228.0f + static_cast<float>(i) * 96.0f;
    g_w.row_bg[i].pin(create_ui2_panel(g_w.drawer.obj, nullptr, 24.0f, ry,
                                       kDrawerW - 48.0f, 82.0f, 0.07f, 0.09f,
                                       0.13f, 0.88f));
    g_w.row_rail[i].pin(create_ui2_panel(g_w.row_bg[i].obj, nullptr, 0.0f,
                                         12.0f, 4.0f, 58.0f, acc.ar, acc.ag,
                                         acc.ab, 0.0f));
    g_w.row_title[i].pin(create_ui2_label(g_w.row_bg[i].obj, nullptr, 20.0f,
                                          24.0f, 360.0f, 34.0f, "", 20, 600,
                                          0.96f, 0.98f, 0.99f, 1.0f));
    g_w.row_badge[i].pin(create_ui2_label(g_w.row_bg[i].obj, nullptr, 396.0f,
                                          24.0f, 100.0f, 34.0f, "", 18, 700,
                                          0.58f, 0.64f, 0.72f, 0.95f));
  }

  (void)create_ui2_label(g_w.drawer.obj, "id_max_qdrawer_footer", 26.0f,
                         drawer_h - 46.0f, kDrawerW - 52.0f, 28.0f,
                         "L1 / R1 Tabs    D-Pad Select    X Toggle    O Close",
                         16, 500, 0.58f, 0.64f, 0.72f, 0.90f);

  g_w.built = true;
  g_w.anim_t = 0.0f;
  g_ui_dirty.store(true, std::memory_order_release);
}

void refresh_drawer_contents(bool force_layout_style) {
  if (!g_w.built)
    return;

  const auto snap = toolbox_hero::get_telemetry_summary(true);
  const auto acc = toolbox_hero::accent_rgb(snap.accent);
  const max::Settings cfg = shellui_settings();
  const int tab =
      std::clamp(g_tab.load(std::memory_order_relaxed), 0, kTabCount - 1);
  const int count = row_count_for_tab(tab);
  const int sel = std::clamp(g_row.load(std::memory_order_relaxed), 0,
                             std::max(0, count - 1));

  if (g_w.telemetry_lbl.obj) {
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
    if (g_w.last_telemetry != tbuf) {
      set_ui2_label_text(g_w.telemetry_lbl.obj, tbuf);
      g_w.last_telemetry = tbuf;
    }
  }
  if (g_w.webui_lbl.obj) {
    const std::string line =
        (snap.ip_text == "Offline" || snap.ip_text.empty())
            ? (snap.fw_text + "   Web Studio offline")
            : (snap.fw_text + "   http://" + snap.ip_text + ":9080");
    if (g_w.last_webui != line) {
      set_ui2_label_text(g_w.webui_lbl.obj, line);
      g_w.last_webui = line;
    }
  }

  const bool style_changed = force_layout_style || tab != g_w.last_tab ||
                             sel != g_w.last_sel ||
                             snap.accent != g_w.last_accent;
  if (!style_changed)
    return;

  g_w.last_tab = tab;
  g_w.last_sel = sel;
  g_w.last_accent = snap.accent;

  if (g_w.accent_rail.obj)
    set_ui2_panel_color(g_w.accent_rail.obj, acc.ar, acc.ag, acc.ab, 0.98f);

  for (int i = 0; i < kTabCount; ++i) {
    const bool active = (i == tab);
    if (g_w.tab_bg[i].obj) {
      if (active)
        set_ui2_panel_color(g_w.tab_bg[i].obj, acc.ar, acc.ag, acc.ab, 0.24f);
      else
        set_ui2_panel_color(g_w.tab_bg[i].obj, 0.07f, 0.09f, 0.13f, 0.85f);
    }
    if (g_w.tab_lbl[i].obj) {
      if (active)
        set_ui2_label_color(g_w.tab_lbl[i].obj, acc.ar, acc.ag, acc.ab, 1.0f);
      else
        set_ui2_label_color(g_w.tab_lbl[i].obj, 0.65f, 0.71f, 0.80f, 0.90f);
    }
  }

  for (int i = 0; i < kMaxRows; ++i) {
    const bool visible = (i < count);
    const bool focused = visible && (i == sel);
    if (g_w.row_bg[i].obj) {
      if (!visible)
        set_ui2_panel_color(g_w.row_bg[i].obj, 0.0f, 0.0f, 0.0f, 0.0f);
      else if (focused)
        set_ui2_panel_color(g_w.row_bg[i].obj, 0.11f, 0.14f, 0.20f, 0.96f);
      else
        set_ui2_panel_color(g_w.row_bg[i].obj, 0.07f, 0.09f, 0.13f, 0.86f);
    }
    if (g_w.row_rail[i].obj) {
      set_ui2_panel_color(g_w.row_rail[i].obj, acc.ar, acc.ag, acc.ab,
                          focused ? 1.0f : 0.0f);
    }
    if (!visible) {
      set_ui2_label_text(g_w.row_title[i].obj, "");
      set_ui2_label_text(g_w.row_badge[i].obj, "");
      continue;
    }

    const RowSpec &spec = kTabRows[tab][i];
    set_ui2_label_text(g_w.row_title[i].obj, spec.label);
    if (is_toggle_row(spec)) {
      const bool on = eval_toggle_state(spec, cfg, snap.accent);
      set_ui2_label_text(g_w.row_badge[i].obj, on ? "ON" : "OFF");
      if (on)
        set_ui2_label_color(g_w.row_badge[i].obj, 0.20f, 0.83f, 0.60f, 1.0f);
      else
        set_ui2_label_color(g_w.row_badge[i].obj, 0.58f, 0.64f, 0.72f, 0.85f);
    } else {
      set_ui2_label_text(g_w.row_badge[i].obj, "Open");
      set_ui2_label_color(g_w.row_badge[i].obj, acc.ar, acc.ag, acc.ab, 0.95f);
    }
  }
}

void dispatch_pending_ui_actions() {
  std::deque<UiTarget> local;
  {
    std::lock_guard<std::mutex> lk(g_action_mu);
    local.swap(g_ui_actions);
  }
  for (UiTarget tgt : local) {
    close();
    if (tgt == UiTarget::Toolbox) {
      GoToURI(shellui_debug_settings_toolbox_uri());
    } else if (tgt == UiTarget::Cheats) {
      GoToURI("MaxHEN?Cheats");
    } else if (tgt == UiTarget::MusicFocus) {
      GoToURI("MaxHEN?MusicFocus");
    } else if (tgt == UiTarget::HomeHub) {
#if defined(PS5) || defined(__PROSPERO__)
      if (!max::shellui::folders::open_rnps_hub())
        GoToURI(shellui_debug_settings_toolbox_uri());
#else
      GoToURI(shellui_debug_settings_toolbox_uri());
#endif
    }
  }
}

} // namespace

bool is_open() { return g_open.load(std::memory_order_acquire); }

void open() {
  g_reset_input_edge.store(true, std::memory_order_release);
  g_open.store(true, std::memory_order_release);
  g_ui_dirty.store(true, std::memory_order_release);
}

void close() {
  g_reset_input_edge.store(true, std::memory_order_release);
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

  // On open(), seed prev_buttons with current held buttons (e.g., L1+R1+Options)
  // so releasing or holding the trigger combo never fires a spurious edge.
  if (g_reset_input_edge.exchange(false, std::memory_order_acq_rel)) {
    prev_buttons = cur;
    return true;
  }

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

  const int tab =
      std::clamp(g_tab.load(std::memory_order_relaxed), 0, kTabCount - 1);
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
      const int r =
          std::clamp(g_row.load(std::memory_order_relaxed), 0, count - 1);
      enqueue_action(kTabRows[tab][r]);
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
  const float target_x = g_w.screen_w - kDrawerW - g_w.safe_margin_x;
  const float cur_x = g_w.screen_w + (target_x - g_w.screen_w) * eased;

  auto &th = ensure_thunks();
  if (g_w.drawer.obj && th.panel_x)
    th.panel_x(g_w.drawer.obj, cur_x);
  if (g_w.scrim.obj && th.panel_bg_opacity)
    th.panel_bg_opacity(g_w.scrim.obj, eased);

  const bool dirty = g_ui_dirty.exchange(false, std::memory_order_acq_rel);
  if (dirty || ++g_w.telemetry_frames >= 45) {
    g_w.telemetry_frames = 0;
    refresh_drawer_contents(dirty);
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
