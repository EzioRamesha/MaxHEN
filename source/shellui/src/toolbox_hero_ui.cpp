/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Obsidian Atelier Command Deck rendered at the top of the MaxHEN Toolbox
 * via <user_custom id="id_maxhen_hero_banner"/>.
 *
 * Threading:
 *   A dedicated background poller thread refreshes HeroTelemetrySnapshot at
 *   1 Hz while the Toolbox is visible or a 3s fast-poll lease is active,
 *   and drops back to 3s idle backoff when closed. All theme file reads and
 *   atomic writes happen exclusively on the background poller thread.
 */

#include "toolbox_hero_ui.hpp"

#include "external_symbols.hpp"
#include "hooked_funcs.hpp"
#include "shellui_runtime.hpp"
#include "shellui_state.hpp"

#include <max/fs.h>
#include <max/log.h>
#include <max/net.h>
#include <max/version.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern "C" {
int sceKernelGetCpuTemperature(int *cputemp);
int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);
int get_page_table_stats(int vm, int type, int *total, int *free)
    __attribute__((weak));
}

MonoObject *CreateUIColor(float r, float g, float b, float a);

namespace max::shellui::toolbox_hero {
namespace {

constexpr const char *kPuiUi3Namespace = "Sce.PlayStation.PUI.UI3";
constexpr const char *kCustomElementId = "id_maxhen_hero_banner";
constexpr const char *kThemePathUser = "/user/data/MaxHEN/hero_theme.cfg";
constexpr const char *kThemePathData = "/data/MaxHEN/hero_theme.cfg";
constexpr const char *kCustomBannerUser = "/user/data/MaxHEN/hero_bg_custom.png";
constexpr const char *kCustomBannerData = "/data/MaxHEN/hero_bg_custom.png";
constexpr const char *kDefaultBannerPath = "/user/data/MaxHEN/hero_bg.png";
constexpr const char *kQrImagePath = "/user/data/MaxHEN/webui_qr.png";

constexpr float kDeckW = 1300.0f;
constexpr float kDeckH = 236.0f;

struct ThemeConfig {
  std::string accent = "sunset";
  int opacity_pct = 92;
  std::string bg_image;
};

struct HeroPalette {
  AccentRgb rgb{};
  float bg_alpha = 0.92f;
  std::string accent_name = "sunset";
  std::string bg_image;
};

struct HeroTelemetrySnapshot {
  bool ready = false;
  std::string fw_text = "PS5";
  std::string ip_text = "Offline";
  int cpu_temp = -1;
  int soc_temp = -1;
  int ssd_temp = -1;
  int fan_pct = -1;
  float power_w = -1.0f;
  int ram_used_mb = -1;
  int ram_total_mb = -1;
  int pt_free_pct = -1;
  bool has_qr = false;
  std::string logo_path;
  HeroPalette palette{};
  uint64_t generation = 0;
  uint64_t palette_generation = 0;
};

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

struct LiveDeckHandles {
  bool attached = false;
  uint64_t last_generation = 0;
  uint64_t last_palette_gen = 0;

  PinnedWidget webui_lbl;
  PinnedWidget thermal_val_lbl;
  PinnedWidget thermal_bar;
  PinnedWidget cooling_val_lbl;
  PinnedWidget memory_val_lbl;
  PinnedWidget memory_bar;

  PinnedWidget hero_bg_img;
  PinnedWidget hero_scrim;
  PinnedWidget hero_rail;
  PinnedWidget hero_theme_lbl;

  PinnedWidget host_item;
  PinnedWidget fullscreen_bg;
  PinnedWidget fs_bg_img;
  PinnedWidget fs_bg_scrim;
  PinnedWidget themed_root_panel;
  bool fs_bg_logged = false;

  std::string last_webui;
  std::string last_thermal;
  std::string last_cooling;
  std::string last_memory;
  int last_thermal_bucket = -1;
  int last_memory_bucket = -1;
};

std::mutex g_snap_mu;
HeroTelemetrySnapshot g_snap{};
LiveDeckHandles g_live{};

std::atomic<bool> g_poller_started{false};
std::atomic<bool> g_poller_stop{false};
std::atomic<bool> g_panel_visible{false};
std::atomic<int64_t> g_fast_poll_until_ms{0};
std::atomic<bool> g_theme_dirty{true};
std::mutex g_write_mu;
std::string g_pending_accent_write;
pthread_t g_poller_thread{};

int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

uint64_t stat_sig(const char *path) {
  struct stat st {};
  if (!path || ::stat(path, &st) != 0)
    return 0;
  return (static_cast<uint64_t>(st.st_mtime) << 24) ^
         static_cast<uint64_t>(st.st_size);
}

uint64_t theme_files_signature() {
  return stat_sig(kThemePathUser) ^ (stat_sig(kThemePathData) << 1) ^
         (stat_sig(kCustomBannerUser) << 2) ^
         (stat_sig(kCustomBannerData) << 3);
}

ThemeConfig parse_theme_file_bg() {
  ThemeConfig cfg{};
  const char *paths[] = {kThemePathUser, kThemePathData};
  FILE *fp = nullptr;
  for (const char *p : paths) {
    fp = std::fopen(p, "r");
    if (fp)
      break;
  }
  if (fp) {
    char buf[256];
    while (std::fgets(buf, sizeof(buf), fp)) {
      std::string line(buf);
      while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
        line.pop_back();
      if (line.rfind("theme=", 0) == 0)
        cfg.accent = normalize_accent(line.substr(6));
      else if (line.rfind("accent=", 0) == 0)
        cfg.accent = normalize_accent(line.substr(7));
      else if (line.rfind("opacity=", 0) == 0) {
        const int pct = std::atoi(line.substr(8).c_str());
        if (pct >= 30 && pct <= 100)
          cfg.opacity_pct = pct;
      } else if (line.rfind("banner=", 0) == 0) {
        cfg.bg_image = line.substr(7);
      }
    }
    std::fclose(fp);
  }
  return cfg;
}

HeroPalette build_palette_bg() {
  ThemeConfig cfg = parse_theme_file_bg();
  const AccentRgb rgb = accent_rgb(cfg.accent);
  if (cfg.bg_image.empty()) {
    if (::access(kCustomBannerUser, R_OK) == 0) {
      cfg.bg_image = kCustomBannerUser;
    } else if (::access(kCustomBannerData, R_OK) == 0) {
      cfg.bg_image = kCustomBannerData;
    } else if (rgb.default_banner && ::access(rgb.default_banner, R_OK) == 0) {
      cfg.bg_image = rgb.default_banner;
    } else if (::access(kDefaultBannerPath, R_OK) == 0) {
      cfg.bg_image = kDefaultBannerPath;
    }
  } else if (::access(cfg.bg_image.c_str(), R_OK) != 0) {
    cfg.bg_image =
        (rgb.default_banner && ::access(rgb.default_banner, R_OK) == 0)
            ? rgb.default_banner
            : "";
  }

  HeroPalette pal{};
  pal.accent_name = cfg.accent;
  pal.rgb = rgb;
  pal.bg_alpha = static_cast<float>(cfg.opacity_pct) / 100.0f;
  pal.bg_image = std::move(cfg.bg_image);
  return pal;
}

void flush_pending_accent_write_bg() {
  std::string next_accent;
  {
    std::lock_guard<std::mutex> lk(g_write_mu);
    if (g_pending_accent_write.empty())
      return;
    next_accent.swap(g_pending_accent_write);
  }

  ThemeConfig cfg = parse_theme_file_bg();
  cfg.accent = normalize_accent(next_accent);
  std::string content = "accent=" + cfg.accent + "\nopacity=" +
                        std::to_string(cfg.opacity_pct) + "\n";
  if (!cfg.bg_image.empty())
    content += "banner=" + cfg.bg_image + "\n";

  if (!write_file_atomic(kThemePathUser, content.data(), content.size())) {
    LOG_WARN("[toolbox_hero] failed to write %s", kThemePathUser);
  }
  g_theme_dirty.store(true, std::memory_order_release);
}

std::string query_firmware_version() {
  OrbisKernelSwVersion sw{};
  sw.pad0 = sizeof(sw);
  if (sceKernelGetProsperoSystemSwVersion &&
      sceKernelGetProsperoSystemSwVersion(&sw) == 0 && sw.version != 0) {
    const unsigned maj = (sw.version >> 24) & 0xFFu;
    const unsigned min = (sw.version >> 16) & 0xFFu;
    char fbuf[32];
    std::snprintf(fbuf, sizeof(fbuf), "FW %X.%02X", maj, min);
    return fbuf;
  }
  return "PS5";
}

std::string find_logo_path() {
  const char *candidates[] = {
      "/user/data/MaxHEN/maxhen.png",
      "/user/data/MaxHEN/assets/icon_xml_about.png",
  };
  for (const char *c : candidates) {
    if (::access(c, R_OK) == 0)
      return c;
  }
  return {};
}

void collect_telemetry_once(std::string &cached_fw) {
  flush_pending_accent_write_bg();

  if (cached_fw.empty())
    cached_fw = query_firmware_version();

  HeroTelemetrySnapshot next{};
  next.ready = true;
  next.fw_text = cached_fw;

  char ip[64] = {};
  if (max_net_get_ip_address(ip, sizeof(ip)) == 0 && ip[0] != '\0')
    next.ip_text = ip;
  else
    next.ip_text = "Offline";

  int cpu = -1;
  if (sceKernelGetCpuTemperature(&cpu) == 0 && cpu > 0 && cpu < 135)
    next.cpu_temp = cpu;

  int soc = -1;
  if (sceKernelGetSocSensorTemperature(0, &soc) == 0 && soc > 0 && soc < 135)
    next.soc_temp = soc;

  int ssd = -1;
  if (sceKernelGetSocSensorTemperature(2, &ssd) == 0 && ssd >= 15 && ssd <= 130)
    next.ssd_temp = ssd;

  if (sceKernelGetCurrentFanDuty) {
    uint16_t duty = 0;
    uint64_t chassis = 0;
    if (sceKernelGetCurrentFanDuty(&duty, &chassis) == 0) {
      const int pct =
          static_cast<int>((static_cast<double>(duty) * 100.0) / 1024.0 + 0.5);
      next.fan_pct = std::clamp(pct, 0, 100);
    }
  }

  if (sceKernelGetSocPowerConsumption) {
    struct {
      uint32_t u32[28];
    } sample{};
    if (sceKernelGetSocPowerConsumption(&sample) == 0) {
      uint32_t total_mw = 0;
      for (int lane = 0; lane < 8; ++lane)
        total_mw += sample.u32[lane * 3];
      if (total_mw > 0)
        next.power_w = static_cast<float>(total_mw) / 1000.0f;
    }
  }

  if (get_page_table_stats) {
    int pt_total = 0, pt_free = 0;
    if (get_page_table_stats(0, 0, &pt_total, &pt_free) == 0 && pt_total > 0) {
      next.pt_free_pct = std::clamp((pt_free * 100) / pt_total, 0, 100);
    }
    int ram_total = 0, ram_free = 0;
    if (get_page_table_stats(0, 2, &ram_total, &ram_free) == 0 &&
        ram_total > 0) {
      next.ram_total_mb = ram_total;
      next.ram_used_mb = (ram_total > ram_free) ? (ram_total - ram_free) : 0;
    }
  }
  if (next.ram_total_mb <= 0) {
    uint64_t page_size = 4096;
    uint64_t page_count = 0;
    uint64_t free_count = 0;
    size_t len = sizeof(page_size);
    (void)::sysctlbyname("hw.pagesize", &page_size, &len, nullptr, 0);
    len = sizeof(page_count);
    const int rc1 = ::sysctlbyname("vm.stats.vm.v_page_count", &page_count,
                                   &len, nullptr, 0);
    len = sizeof(free_count);
    const int rc2 = ::sysctlbyname("vm.stats.vm.v_free_count", &free_count,
                                   &len, nullptr, 0);
    if (rc1 == 0 && rc2 == 0 && page_count > 0) {
      next.ram_total_mb =
          static_cast<int>((page_count * page_size) / (1024ULL * 1024ULL));
      const int free_mb =
          static_cast<int>((free_count * page_size) / (1024ULL * 1024ULL));
      next.ram_used_mb =
          (next.ram_total_mb > free_mb) ? (next.ram_total_mb - free_mb) : 0;
    }
  }

  next.has_qr = (::access(kQrImagePath, R_OK) == 0);
  next.logo_path = find_logo_path();

  static uint64_t last_theme_sig = 0;
  const uint64_t cur_theme_sig = theme_files_signature();
  const bool sig_changed = (cur_theme_sig != last_theme_sig);
  const bool reload_theme =
      g_theme_dirty.exchange(false, std::memory_order_acq_rel) || sig_changed;
  HeroPalette loaded_pal{};
  if (reload_theme) {
    loaded_pal = build_palette_bg();
    last_theme_sig = cur_theme_sig;
  }

  {
    std::lock_guard<std::mutex> lk(g_snap_mu);
    if (reload_theme || !g_snap.ready) {
      next.palette = reload_theme ? loaded_pal : build_palette_bg();
      next.palette_generation = g_snap.palette_generation + 1;
    } else {
      next.palette = g_snap.palette;
      next.palette_generation = g_snap.palette_generation;
    }
    next.generation = g_snap.generation + 1;
    g_snap = std::move(next);
  }
}

bool fast_poll_active() {
  return g_panel_visible.load(std::memory_order_relaxed) ||
         monotonic_ms() < g_fast_poll_until_ms.load(std::memory_order_relaxed);
}

void *telemetry_poller_main(void *) {
  std::string cached_fw;
  while (!g_poller_stop.load(std::memory_order_acquire)) {
    const bool fast = fast_poll_active();
    const bool dirty = g_theme_dirty.load(std::memory_order_relaxed);
    if (fast || dirty || cached_fw.empty()) {
      collect_telemetry_once(cached_fw);
    }
    const int sleep_steps = fast ? 10 : 30; // 1.0s active, 3.0s idle
    for (int i = 0;
         i < sleep_steps && !g_poller_stop.load(std::memory_order_acquire);
         ++i) {
      if (!fast && (fast_poll_active() ||
                    g_theme_dirty.load(std::memory_order_relaxed))) {
        break;
      }
      ::usleep(100000);
    }
  }
  return nullptr;
}

void ensure_poller_started() {
  bool expected = false;
  if (!g_poller_started.compare_exchange_strong(expected, true,
                                                std::memory_order_acq_rel)) {
    return;
  }
  g_poller_stop.store(false, std::memory_order_release);
  if (pthread_create(&g_poller_thread, nullptr, telemetry_poller_main,
                     nullptr) != 0) {
    g_poller_started.store(false, std::memory_order_release);
    LOG_WARN("[toolbox_hero] failed to start background telemetry poller");
  }
}

HeroTelemetrySnapshot snapshot_copy() {
  std::lock_guard<std::mutex> lk(g_snap_mu);
  return g_snap;
}

// ---------------------------------------------------------------------------
// Mono UI3 Helpers
// ---------------------------------------------------------------------------

MonoDomain *current_domain() {
  return mono_domain_get ? mono_domain_get() : nullptr;
}

MonoObject *new_ui3_object(const char *class_name) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *domain = current_domain();
  if (!pui || !domain || !class_name || !mono_class_from_name ||
      !mono_object_new || !mono_runtime_object_init) {
    return nullptr;
  }
  MonoClass *klass = mono_class_from_name(pui, kPuiUi3Namespace, class_name);
  if (!klass)
    return nullptr;
  MonoObject *obj = mono_object_new(domain, klass);
  if (obj)
    mono_runtime_object_init(obj);
  return obj;
}

bool set_prop(MonoObject *obj, const char *class_name, const char *prop_name,
              void *value) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !obj || !class_name || !prop_name || !mono_class_from_name ||
      !mono_class_get_property_from_name || !mono_property_get_set_method ||
      !mono_runtime_invoke) {
    return false;
  }
  MonoClass *klass = mono_class_from_name(pui, kPuiUi3Namespace, class_name);
  MonoProperty *prop =
      klass ? mono_class_get_property_from_name(klass, prop_name) : nullptr;
  MonoMethod *setter = prop ? mono_property_get_set_method(prop) : nullptr;
  if (!setter)
    return false;
  void *args[] = {value};
  MonoObject *exc = nullptr;
  mono_runtime_invoke(setter, obj, args, &exc);
  return exc == nullptr;
}

bool set_float(MonoObject *obj, const char *class_name, const char *prop_name,
               float val) {
  return set_prop(obj, class_name, prop_name, &val);
}

bool set_int(MonoObject *obj, const char *class_name, const char *prop_name,
             int val) {
  return set_prop(obj, class_name, prop_name, &val);
}

bool set_bool(MonoObject *obj, const char *class_name, const char *prop_name,
              bool val) {
  return set_prop(obj, class_name, prop_name, &val);
}

bool set_color(MonoObject *obj, const char *class_name, const char *prop_name,
               float r, float g, float b, float a) {
  MonoObject *col = CreateUIColor(r, g, b, a);
  return col ? set_prop(obj, class_name, prop_name, col) : false;
}

bool set_label_text(MonoObject *lbl, const std::string &text) {
  MonoDomain *domain = current_domain();
  if (!lbl || !domain || !mono_string_new)
    return false;
  MonoString *ms = mono_string_new(domain, text.c_str());
  return ms ? set_prop(lbl, "Label", "Text", ms) : false;
}

void call_init_elements(MonoObject *obj, const char *class_name) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !obj || !class_name || !mono_class_from_name ||
      !mono_class_get_method_from_name || !mono_runtime_invoke) {
    return;
  }
  MonoClass *cls = mono_class_from_name(pui, kPuiUi3Namespace, class_name);
  MonoMethod *m =
      cls ? mono_class_get_method_from_name(cls, "InitializeElements", 0)
          : nullptr;
  if (m) {
    MonoObject *exc = nullptr;
    mono_runtime_invoke(m, obj, nullptr, &exc);
  }
}

MonoObject *get_widget_prop(MonoObject *obj, const char *prop_name) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !obj || !prop_name || !mono_class_from_name ||
      !mono_class_get_property_from_name || !mono_property_get_get_method ||
      !mono_runtime_invoke) {
    return nullptr;
  }
  MonoClass *cls = mono_class_from_name(pui, kPuiUi3Namespace, "Widget");
  MonoProperty *prop =
      cls ? mono_class_get_property_from_name(cls, prop_name) : nullptr;
  MonoMethod *getter = prop ? mono_property_get_get_method(prop) : nullptr;
  if (!getter)
    return nullptr;
  MonoObject *exc = nullptr;
  MonoObject *res = mono_runtime_invoke(getter, obj, nullptr, &exc);
  return exc ? nullptr : res;
}

bool prepend_child(MonoObject *parent, MonoObject *child) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !parent || !child || !mono_class_from_name ||
      !mono_class_get_method_from_name || !mono_runtime_invoke) {
    return false;
  }
  MonoClass *wcls = mono_class_from_name(pui, kPuiUi3Namespace, "Widget");
  if (!wcls)
    return false;
  if (MonoMethod *ins_idx =
          mono_class_get_method_from_name(wcls, "InsertChild", 2)) {
    int zero = 0;
    void *args[] = {child, &zero};
    MonoObject *exc = nullptr;
    mono_runtime_invoke(ins_idx, parent, args, &exc);
    if (!exc)
      return true;
  }
  if (MonoMethod *prep = mono_class_get_method_from_name(wcls, "PrependChild", 1)) {
    void *args[] = {child};
    MonoObject *exc = nullptr;
    mono_runtime_invoke(prep, parent, args, &exc);
    if (!exc)
      return true;
  }
  MonoObject *first = get_widget_prop(parent, "FirstChild");
  if (first) {
    if (MonoMethod *ins =
            mono_class_get_method_from_name(wcls, "InsertChildBefore", 2)) {
      void *args[] = {child, first};
      MonoObject *exc = nullptr;
      mono_runtime_invoke(ins, parent, args, &exc);
      if (!exc)
        return true;
    }
  }
  return false;
}

void remove_from_parent(MonoObject *widget) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !widget || !mono_class_from_name ||
      !mono_class_get_method_from_name || !mono_runtime_invoke) {
    return;
  }
  MonoClass *wcls = mono_class_from_name(pui, kPuiUi3Namespace, "Widget");
  MonoMethod *rem =
      wcls ? mono_class_get_method_from_name(wcls, "RemoveFromParent", 0)
           : nullptr;
  if (!rem)
    return;
  MonoObject *exc = nullptr;
  mono_runtime_invoke(rem, widget, nullptr, &exc);
}

void append_child(MonoObject *parent, MonoObject *child) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !parent || !child || !mono_class_from_name ||
      !mono_class_get_method_from_name || !mono_runtime_invoke) {
    return;
  }
  MonoClass *widget_cls =
      mono_class_from_name(pui, kPuiUi3Namespace, "Widget");
  MonoMethod *append_m =
      widget_cls
          ? mono_class_get_method_from_name(widget_cls, "AppendChild", 1)
          : nullptr;
  if (!append_m)
    return;
  void *args[] = {child};
  MonoObject *exc = nullptr;
  mono_runtime_invoke(append_m, parent, args, &exc);
}

void load_image_async(MonoObject *img_box, const std::string &path) {
  if (!img_box || path.empty())
    return;
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *dom = current_domain();
  if (!pui || !dom || !mono_class_from_name ||
      !mono_class_get_method_from_name || !mono_runtime_invoke ||
      !mono_string_new) {
    return;
  }
  MonoClass *cls = mono_class_from_name(pui, kPuiUi3Namespace, "ImageBox");
  MonoMethod *la =
      cls ? mono_class_get_method_from_name(cls, "LoadAsync", 1) : nullptr;
  if (!la)
    return;
  MonoString *uri = mono_string_new(dom, path.c_str());
  if (!uri)
    return;
  void *args[] = {uri};
  MonoObject *exc = nullptr;
  mono_runtime_invoke(la, img_box, args, &exc);
}

MonoObject *make_rect_panel(float x, float y, float w, float h, float r,
                            float g, float b, float a) {
  MonoObject *p = new_ui3_object("Panel");
  if (!p)
    return nullptr;
  set_float(p, "Widget", "X", x);
  set_float(p, "Widget", "Y", y);
  set_float(p, "Widget", "Width", w);
  set_float(p, "Widget", "Height", h);
  set_color(p, "Panel", "BackgroundColor", r, g, b, a);
  return p;
}

MonoObject *make_label(float x, float y, float w, float h,
                       const std::string &text, float r, float g, float b,
                       float a, int font_size = 0, int font_weight = 0) {
  MonoObject *lbl = new_ui3_object("Label");
  if (!lbl)
    return nullptr;
  set_float(lbl, "Widget", "X", x);
  set_float(lbl, "Widget", "Y", y);
  set_float(lbl, "Widget", "Width", w);
  set_float(lbl, "Widget", "Height", h);
  if (font_size > 0) {
    if (MonoObject *font =
            CreateUIFont(font_size, /*style=*/0, font_weight)) {
      set_prop(lbl, "Label", "Font", font);
    }
  }
  set_label_text(lbl, text);
  set_color(lbl, "Label", "TextColor", r, g, b, a);
  return lbl;
}

MonoObject *make_progress_bar(float x, float y, float w, float h,
                              float progress, float r, float g, float b) {
  MonoObject *bar = new_ui3_object("ProgressBar");
  if (!bar)
    return nullptr;
  set_float(bar, "Widget", "X", x);
  set_float(bar, "Widget", "Y", y);
  set_float(bar, "Widget", "Width", w);
  set_float(bar, "Widget", "Height", h);
  set_int(bar, "ProgressBar", "Type", 0);
  set_int(bar, "ProgressBar", "Status", 0);
  set_color(bar, "ProgressBar", "OuterBarColor", 0.16f, 0.21f, 0.30f, 0.85f);
  set_color(bar, "ProgressBar", "InnerBarColor", r, g, b, 0.96f);
  set_float(bar, "ProgressBar", "Progress", std::clamp(progress, 0.0f, 1.0f));
  return bar;
}

// ---------------------------------------------------------------------------
// Telemetry Formatting & Semantic Color Helpers
// ---------------------------------------------------------------------------

void thermal_color(int peak_c, int &bucket, float &r, float &g, float &b) {
  if (peak_c >= 82) {
    bucket = 2;
    r = 0.96f;
    g = 0.25f;
    b = 0.37f;
  } else if (peak_c >= 70) {
    bucket = 1;
    r = 0.96f;
    g = 0.72f;
    b = 0.31f;
  } else {
    bucket = 0;
    r = 0.20f;
    g = 0.83f;
    b = 0.60f;
  }
}

void memory_color(int pt_free_pct, float ram_ratio, int &bucket, float &r,
                  float &g, float &b) {
  if ((pt_free_pct >= 0 && pt_free_pct < 15) || ram_ratio >= 0.90f) {
    bucket = 2;
    r = 0.96f;
    g = 0.25f;
    b = 0.37f;
  } else if ((pt_free_pct >= 0 && pt_free_pct < 30) || ram_ratio >= 0.78f) {
    bucket = 1;
    r = 0.96f;
    g = 0.72f;
    b = 0.31f;
  } else {
    bucket = 0;
    r = 0.20f;
    g = 0.83f;
    b = 0.60f;
  }
}

std::string format_webui_line(const HeroTelemetrySnapshot &s) {
  if (s.ip_text == "Offline" || s.ip_text.empty())
    return "Web Studio offline";
  return "Web Studio   http://" + s.ip_text + ":9080";
}

std::string format_thermal_line(const HeroTelemetrySnapshot &s, int &peak_c,
                                float &progress) {
  char buf[96];
  if (s.cpu_temp > 0 && s.soc_temp > 0) {
    peak_c = std::max(s.cpu_temp, s.soc_temp);
    std::snprintf(buf, sizeof(buf), "CPU %d°C   SoC %d°C", s.cpu_temp,
                  s.soc_temp);
  } else if (s.cpu_temp > 0) {
    peak_c = s.cpu_temp;
    std::snprintf(buf, sizeof(buf), "CPU %d°C", s.cpu_temp);
  } else {
    peak_c = 50;
    std::snprintf(buf, sizeof(buf), "Sampling sensors...");
  }
  progress = std::clamp(static_cast<float>(peak_c - 30) / 65.0f, 0.06f, 1.0f);
  return buf;
}

std::string format_cooling_line(const HeroTelemetrySnapshot &s) {
  char buf[96];
  if (s.fan_pct >= 0 && s.power_w > 0.1f) {
    std::snprintf(buf, sizeof(buf), "Fan %d%%   %.0f W", s.fan_pct,
                  static_cast<double>(s.power_w));
  } else if (s.fan_pct >= 0 && s.ssd_temp > 0) {
    std::snprintf(buf, sizeof(buf), "Fan %d%%   SSD %d°C", s.fan_pct,
                  s.ssd_temp);
  } else if (s.fan_pct >= 0) {
    std::snprintf(buf, sizeof(buf), "Fan %d%%", s.fan_pct);
  } else if (s.power_w > 0.1f) {
    std::snprintf(buf, sizeof(buf), "SoC %.0f W",
                  static_cast<double>(s.power_w));
  } else {
    std::snprintf(buf, sizeof(buf), "Auto cooling active");
  }
  return buf;
}

std::string format_memory_line(const HeroTelemetrySnapshot &s,
                               float &ram_ratio) {
  char buf[96];
  if (s.ram_total_mb > 0 && s.ram_used_mb >= 0) {
    const double used_gb = static_cast<double>(s.ram_used_mb) / 1024.0;
    const double tot_gb = static_cast<double>(s.ram_total_mb) / 1024.0;
    ram_ratio = std::clamp(static_cast<float>(s.ram_used_mb) /
                               static_cast<float>(s.ram_total_mb),
                           0.05f, 1.0f);
    if (s.pt_free_pct >= 0) {
      std::snprintf(buf, sizeof(buf), "%.1f / %.0f GB   PT %d%% free", used_gb,
                    tot_gb, s.pt_free_pct);
    } else {
      std::snprintf(buf, sizeof(buf), "%.1f / %.0f GB RAM", used_gb, tot_gb);
    }
  } else if (s.pt_free_pct >= 0) {
    ram_ratio = std::clamp(1.0f - static_cast<float>(s.pt_free_pct) / 100.0f,
                           0.05f, 1.0f);
    std::snprintf(buf, sizeof(buf), "Page Table %d%% free", s.pt_free_pct);
  } else {
    ram_ratio = 0.20f;
    std::snprintf(buf, sizeof(buf), "Memory nominal");
  }
  return buf;
}

void build_tile_frame(MonoObject *card, float x, float y, float w, float h,
                      const std::string &caption, const AccentRgb &acc) {
  MonoObject *tile = make_rect_panel(x, y, w, h, acc.tile_r, acc.tile_g,
                                     acc.tile_b, acc.tile_a);
  if (!tile)
    return;
  if (MonoObject *rim =
          make_rect_panel(0.0f, 0.0f, w, 1.0f, 1.0f, 1.0f, 1.0f, 0.24f)) {
    append_child(tile, rim);
  }
  if (MonoObject *tick = make_rect_panel(0.0f, 1.0f, 3.0f, 22.0f, acc.ar,
                                         acc.ag, acc.ab, 0.92f)) {
    append_child(tile, tick);
  }
  if (MonoObject *lbl = make_label(14.0f, 8.0f, w - 24.0f, 24.0f, caption,
                                   acc.mut_r, acc.mut_g, acc.mut_b, 0.95f, 18,
                                   600)) {
    append_child(tile, lbl);
  }
  append_child(card, tile);
}

} // namespace

std::string normalize_accent(const std::string &accent) {
  if (accent == "sunset" || accent == "aero" || accent == "aurora" ||
      accent == "emerald" || accent == "crimson" || accent == "obsidian")
    return accent;
  if (accent == "amber" || accent == "gold")
    return "obsidian";
  if (accent == "ps5")
    return "aurora";
  if (accent == "cyan" || accent == "ice" || accent == "light")
    return "aero";
  return "sunset";
}

AccentRgb accent_rgb(const std::string &accent) {
  const std::string norm = normalize_accent(accent);
  if (norm == "aero") {
    // Bright Ceramic Pearl & Holographic Sapphire (Light Glass)
    return {0.00f, 0.44f, 0.95f, 0.02f, 0.58f, 0.98f,
            0.94f, 0.96f, 0.99f, 1.00f, 1.00f, 1.00f, 0.86f,
            0.04f, 0.07f, 0.14f, 0.29f, 0.36f, 0.46f, 0.12f,
            "/user/data/MaxHEN/assets/hero_bg_aero.png"};
  }
  if (norm == "aurora") {
    // Luminous Sapphire-Cyan-Violet Aurora Ribbon
    return {0.22f, 0.82f, 1.00f, 0.65f, 0.93f, 1.00f,
            0.12f, 0.20f, 0.48f, 0.08f, 0.14f, 0.34f, 0.72f,
            0.98f, 0.99f, 1.00f, 0.78f, 0.88f, 0.98f, 0.18f,
            "/user/data/MaxHEN/assets/hero_bg_aurora.png"};
  }
  if (norm == "emerald") {
    // Lush Emerald Oasis
    return {0.20f, 0.88f, 0.64f, 0.56f, 0.96f, 0.80f,
            0.05f, 0.24f, 0.20f, 0.04f, 0.18f, 0.15f, 0.78f,
            0.96f, 1.00f, 0.98f, 0.72f, 0.90f, 0.84f, 0.24f,
            "/user/data/MaxHEN/assets/hero_bg_aurora.png"};
  }
  if (norm == "crimson") {
    // Ruby Coral Pulse
    return {1.00f, 0.45f, 0.56f, 1.00f, 0.72f, 0.78f,
            0.34f, 0.08f, 0.18f, 0.24f, 0.06f, 0.13f, 0.76f,
            1.00f, 0.96f, 0.97f, 0.92f, 0.74f, 0.80f, 0.22f,
            "/user/data/MaxHEN/assets/hero_bg_sunset.png"};
  }
  if (norm == "obsidian") {
    // Obsidian Gold (Dark Anodized)
    return {0.96f, 0.72f, 0.31f, 1.00f, 0.84f, 0.52f,
            0.04f, 0.05f, 0.07f, 0.07f, 0.09f, 0.13f, 0.90f,
            0.97f, 0.98f, 0.99f, 0.58f, 0.64f, 0.72f, 0.55f,
            "/user/data/MaxHEN/assets/hero_bg_obsidian.png"};
  }
  // Default: Sunset Magenta & Gold (Vibrant Rose-Coral-Gold + Plum Tinted Glass)
  return {1.00f, 0.94f, 0.48f, 1.00f, 0.96f, 0.68f,
          0.78f, 0.26f, 0.52f, 0.26f, 0.08f, 0.28f, 0.74f,
          1.00f, 0.98f, 0.99f, 0.95f, 0.82f, 0.88f, 0.14f,
          "/user/data/MaxHEN/assets/hero_bg_sunset.png"};
}

void detach_panel() {
  g_panel_visible.store(false, std::memory_order_release);
  if (g_live.fullscreen_bg.obj)
    remove_from_parent(g_live.fullscreen_bg.obj);
  if (g_live.themed_root_panel.obj) {
    set_color(g_live.themed_root_panel.obj, "Panel", "BackgroundColor", 0.0f,
              0.0f, 0.0f, 0.0f);
    set_bool(g_live.themed_root_panel.obj, "Panel", "BackgroundVisibility",
             false);
  }
  g_live.host_item.reset();
  g_live.themed_root_panel.reset();
  g_live.fullscreen_bg.reset();
  g_live.fs_bg_img.reset();
  g_live.fs_bg_scrim.reset();
  g_live.hero_bg_img.reset();
  g_live.hero_scrim.reset();
  g_live.hero_rail.reset();
  g_live.hero_theme_lbl.reset();
  g_live.webui_lbl.reset();
  g_live.thermal_val_lbl.reset();
  g_live.thermal_bar.reset();
  g_live.cooling_val_lbl.reset();
  g_live.memory_val_lbl.reset();
  g_live.memory_bar.reset();
  g_live = LiveDeckHandles{};
}

void shutdown() {
  detach_panel();
  if (g_poller_started.exchange(false, std::memory_order_acq_rel)) {
    g_poller_stop.store(true, std::memory_order_release);
    pthread_join(g_poller_thread, nullptr);
  }
}

static void try_attach_fullscreen_bg(const HeroTelemetrySnapshot &snap) {
  if (g_live.fullscreen_bg.obj || g_live.themed_root_panel.obj ||
      !g_live.host_item.obj)
    return;
  MonoObject *top_root = g_live.host_item.obj;
  MonoObject *prev_root = nullptr;
  int hops = 0;
  for (; hops < 24; ++hops) {
    MonoObject *p = get_widget_prop(top_root, "Parent");
    if (!p)
      break;
    prev_root = top_root;
    top_root = p;
  }
  if (!top_root || top_root == g_live.host_item.obj) {
    if (!g_live.fs_bg_logged) {
      g_live.fs_bg_logged = true;
      LOG_INFO("[toolbox_hero] fs_bg wait: host_item.Parent is still null");
    }
    return;
  }

  const HeroPalette &pal = snap.palette;
  const AccentRgb &acc = pal.rgb;
  MonoObject *fs_bg = make_rect_panel(0.0f, 0.0f, 1920.0f, 1080.0f, acc.card_r,
                                      acc.card_g, acc.card_b, 0.94f);
  if (fs_bg) {
    if (MonoObject *fs_img = new_ui3_object("ImageBox")) {
      call_init_elements(fs_img, "ImageBox");
      set_float(fs_img, "Widget", "X", 0.0f);
      set_float(fs_img, "Widget", "Y", 0.0f);
      set_float(fs_img, "Widget", "Width", 1920.0f);
      set_float(fs_img, "Widget", "Height", 1080.0f);
      set_int(fs_img, "ImageBox", "ImageScaleType", 2);
      if (!pal.bg_image.empty())
        load_image_async(fs_img, pal.bg_image);
      append_child(fs_bg, fs_img);
      g_live.fs_bg_img.pin(fs_img);
    }
    if (MonoObject *fs_scrim = make_rect_panel(
            0.0f, 0.0f, 1920.0f, 1080.0f, acc.card_r, acc.card_g, acc.card_b,
            std::clamp(acc.scrim_a + 0.24f, 0.22f, 0.68f))) {
      append_child(fs_bg, fs_scrim);
      g_live.fs_bg_scrim.pin(fs_scrim);
    }
    if (prepend_child(top_root, fs_bg) ||
        (prev_root && prepend_child(prev_root, fs_bg))) {
      g_live.fullscreen_bg.pin(fs_bg);
      LOG_INFO("[toolbox_hero] attached fullscreen 1920x1080 bg (hops=%d, img=%s)",
               hops, pal.bg_image.c_str());
      return;
    }
  }

  // Fallback: tint the top-level Settings Panel directly if child-prepend is
  // not exposed on this UI3 container. Enable BackgroundVisibility + Style so
  // Sony's container actually renders BackgroundColor.
  auto apply_root_bg = [&](MonoObject *target, const char *label) -> bool {
    if (!target)
      return false;
    if (!set_color(target, "Panel", "BackgroundColor", acc.card_r, acc.card_g,
                   acc.card_b, 0.96f))
      return false;
    (void)set_bool(target, "Panel", "BackgroundVisibility", true);
    (void)set_float(target, "Panel", "BackgroundOpacity", 1.0f);
    (void)set_int(target, "Panel", "BackgroundStyle", 1);
    g_live.themed_root_panel.pin(target);
    LOG_INFO("[toolbox_hero] themed %s Panel.BackgroundColor + Visibility (hops=%d)",
             label, hops);
    return true;
  };
  if (!apply_root_bg(top_root, "top_root") &&
      !apply_root_bg(prev_root, "prev_root") && !g_live.fs_bg_logged) {
    g_live.fs_bg_logged = true;
    LOG_INFO("[toolbox_hero] fs_bg attach failed (hops=%d)", hops);
  }
}

void attach_panel(const std::string &element_id, MonoObject *item) {
  if (element_id != kCustomElementId || !item)
    return;

  detach_panel();
  ensure_poller_started();
  g_panel_visible.store(true, std::memory_order_release);
  g_live.host_item.pin(item);

  const HeroTelemetrySnapshot snap = snapshot_copy();
  const HeroPalette &pal = snap.palette;
  const AccentRgb &acc = pal.rgb;

  MonoObject *card = make_rect_panel(0.0f, 0.0f, kDeckW, kDeckH, acc.card_r,
                                     acc.card_g, acc.card_b, pal.bg_alpha);
  if (!card) {
    LOG_WARN("[toolbox_hero] UI3.Panel unavailable");
    return;
  }

  set_float(item, "Widget", "Width", kDeckW);
  set_float(item, "Widget", "Height", kDeckH);

  // Try attaching immediately; if item.Parent is still null during Reset(),
  // poll_live_update() retries on the very next frame once mounted.
  try_attach_fullscreen_bg(snap);

  if (MonoObject *bg_img = new_ui3_object("ImageBox")) {
    call_init_elements(bg_img, "ImageBox");
    set_float(bg_img, "Widget", "X", 0.0f);
    set_float(bg_img, "Widget", "Y", 0.0f);
    set_float(bg_img, "Widget", "Width", kDeckW);
    set_float(bg_img, "Widget", "Height", kDeckH);
    set_int(bg_img, "ImageBox", "ImageScaleType", 2);
    if (!pal.bg_image.empty())
      load_image_async(bg_img, pal.bg_image);
    append_child(card, bg_img);
    g_live.hero_bg_img.pin(bg_img);
  }
  if (MonoObject *scrim = make_rect_panel(0.0f, 0.0f, kDeckW, kDeckH,
                                          acc.card_r, acc.card_g, acc.card_b,
                                          acc.scrim_a)) {
    append_child(card, scrim);
    g_live.hero_scrim.pin(scrim);
  }

  if (MonoObject *rail = make_rect_panel(0.0f, 0.0f, 5.0f, kDeckH, acc.ar,
                                         acc.ag, acc.ab, 0.98f)) {
    append_child(card, rail);
    g_live.hero_rail.pin(rail);
  }
  if (MonoObject *top_rim = make_rect_panel(5.0f, 0.0f, kDeckW - 5.0f, 1.0f,
                                            1.0f, 1.0f, 1.0f, 0.16f)) {
    append_child(card, top_rim);
  }
  if (MonoObject *bot_rim = make_rect_panel(5.0f, kDeckH - 1.0f, kDeckW - 5.0f,
                                            1.0f, acc.ar, acc.ag, acc.ab,
                                            0.32f)) {
    append_child(card, bot_rim);
  }

  if (!snap.logo_path.empty()) {
    if (MonoObject *logo = new_ui3_object("ImageBox")) {
      call_init_elements(logo, "ImageBox");
      set_float(logo, "Widget", "X", 26.0f);
      set_float(logo, "Widget", "Y", 20.0f);
      set_float(logo, "Widget", "Width", 78.0f);
      set_float(logo, "Widget", "Height", 78.0f);
      set_int(logo, "ImageBox", "ImageScaleType", 1);
      load_image_async(logo, snap.logo_path);
      append_child(card, logo);
    }
  }

  if (MonoObject *brand = make_label(122.0f, 18.0f, 460.0f, 44.0f, "MaxHEN",
                                     acc.ink_r, acc.ink_g, acc.ink_b, 1.00f, 34,
                                     800)) {
    append_child(card, brand);
  }
  const std::string ver_fw =
      std::string(MAXHEN_VERSION) + "   " + snap.fw_text;
  if (MonoObject *ver = make_label(122.0f, 64.0f, 460.0f, 30.0f, ver_fw, acc.sr,
                                   acc.sg, acc.sb, 0.96f, 20, 600)) {
    append_child(card, ver);
  }

  const std::string webui_str = format_webui_line(snap);
  if (MonoObject *webui = make_label(600.0f, 32.0f, 510.0f, 34.0f, webui_str,
                                     acc.ink_r, acc.ink_g, acc.ink_b, 0.96f, 21,
                                     600)) {
    append_child(card, webui);
    g_live.webui_lbl.pin(webui);
    g_live.last_webui = webui_str;
  }
  if (MonoObject *hint =
          make_label(600.0f, 68.0f, 510.0f, 26.0f,
                     "Quick Deck: Hold L1 + R1 + Options", acc.mut_r, acc.mut_g,
                     acc.mut_b, 0.94f, 18, 500)) {
    append_child(card, hint);
  }

  constexpr float kTileY = 114.0f;
  constexpr float kTileW = 346.0f;
  constexpr float kTileH = 102.0f;
  constexpr float kGap = 16.0f;
  constexpr float kTile1X = 26.0f;
  constexpr float kTile2X = kTile1X + kTileW + kGap;
  constexpr float kTile3X = kTile2X + kTileW + kGap;

  // Tile 1: Thermal
  build_tile_frame(card, kTile1X, kTileY, kTileW, kTileH, "Thermal", acc);
  int peak_c = 50;
  float thermal_prog = 0.30f;
  const std::string thermal_str =
      format_thermal_line(snap, peak_c, thermal_prog);
  int t_bucket = 0;
  float tr = 0.20f, tg = 0.83f, tb = 0.60f;
  thermal_color(peak_c, t_bucket, tr, tg, tb);
  if (MonoObject *t_lbl =
          make_label(kTile1X + 14.0f, kTileY + 36.0f, kTileW - 28.0f, 32.0f,
                     thermal_str, tr, tg, tb, 1.00f, 22, 700)) {
    append_child(card, t_lbl);
    g_live.thermal_val_lbl.pin(t_lbl);
    g_live.last_thermal = thermal_str;
    g_live.last_thermal_bucket = t_bucket;
  }
  if (MonoObject *t_bar =
          make_progress_bar(kTile1X + 14.0f, kTileY + 78.0f, kTileW - 28.0f,
                            10.0f, thermal_prog, tr, tg, tb)) {
    append_child(card, t_bar);
    g_live.thermal_bar.pin(t_bar);
  }

  // Tile 2: Cooling & Power
  build_tile_frame(card, kTile2X, kTileY, kTileW, kTileH, "Cooling & Power",
                   acc);
  const std::string cooling_str = format_cooling_line(snap);
  if (MonoObject *c_lbl =
          make_label(kTile2X + 14.0f, kTileY + 36.0f, kTileW - 28.0f, 32.0f,
                     cooling_str, acc.ink_r, acc.ink_g, acc.ink_b, 1.00f, 22,
                     700)) {
    append_child(card, c_lbl);
    g_live.cooling_val_lbl.pin(c_lbl);
    g_live.last_cooling = cooling_str;
  }
  if (MonoObject *c_sub = make_label(
          kTile2X + 14.0f, kTileY + 72.0f, kTileW - 28.0f, 22.0f,
          "Theme: " + pal.accent_name, acc.mut_r, acc.mut_g, acc.mut_b, 0.92f,
          17, 500)) {
    append_child(card, c_sub);
    g_live.hero_theme_lbl.pin(c_sub);
  }

  // Tile 3: Memory & Page Table
  build_tile_frame(card, kTile3X, kTileY, kTileW, kTileH,
                   "Memory & Page Table", acc);
  float ram_ratio = 0.25f;
  const std::string mem_str = format_memory_line(snap, ram_ratio);
  int m_bucket = 0;
  float mr = 0.20f, mg = 0.83f, mb = 0.60f;
  memory_color(snap.pt_free_pct, ram_ratio, m_bucket, mr, mg, mb);
  if (MonoObject *m_lbl =
          make_label(kTile3X + 14.0f, kTileY + 36.0f, kTileW - 28.0f, 32.0f,
                     mem_str, mr, mg, mb, 1.00f, 22, 700)) {
    append_child(card, m_lbl);
    g_live.memory_val_lbl.pin(m_lbl);
    g_live.last_memory = mem_str;
    g_live.last_memory_bucket = m_bucket;
  }
  if (MonoObject *m_bar =
          make_progress_bar(kTile3X + 14.0f, kTileY + 78.0f, kTileW - 28.0f,
                            10.0f, ram_ratio, mr, mg, mb)) {
    append_child(card, m_bar);
    g_live.memory_bar.pin(m_bar);
  }

  // Right Column: Framed Web Studio QR Card
  constexpr float kQrCardX = 1126.0f;
  constexpr float kQrCardY = 20.0f;
  constexpr float kQrCardW = 150.0f;
  constexpr float kQrCardH = 196.0f;
  if (MonoObject *qr_card = make_rect_panel(kQrCardX, kQrCardY, kQrCardW,
                                            kQrCardH, acc.tile_r, acc.tile_g,
                                            acc.tile_b, acc.tile_a)) {
    if (MonoObject *q_rim = make_rect_panel(0.0f, 0.0f, kQrCardW, 1.0f, 1.0f,
                                            1.0f, 1.0f, 0.16f)) {
      append_child(qr_card, q_rim);
    }
    if (snap.has_qr) {
      if (MonoObject *qr_box = new_ui3_object("ImageBox")) {
        call_init_elements(qr_box, "ImageBox");
        set_float(qr_box, "Widget", "X", 14.0f);
        set_float(qr_box, "Widget", "Y", 14.0f);
        set_float(qr_box, "Widget", "Width", 122.0f);
        set_float(qr_box, "Widget", "Height", 122.0f);
        set_int(qr_box, "ImageBox", "ImageScaleType", 1);
        load_image_async(qr_box, kQrImagePath);
        append_child(qr_card, qr_box);
      }
    }
    if (MonoObject *q_cap = make_label(14.0f, 148.0f, 122.0f, 34.0f,
                                       snap.has_qr ? "Scan for WebUI"
                                                   : "WebUI :9080",
                                       acc.sr, acc.sg, acc.sb, 0.92f, 17,
                                       600)) {
      append_child(qr_card, q_cap);
    }
    append_child(card, qr_card);
  }

  g_live.attached = true;
  g_live.last_generation = snap.generation;
  g_live.last_palette_gen = snap.palette_generation;
  append_child(item, card);
}

void poll_live_update() {
  if (!g_live.attached)
    return;
  if (g_ui.active_page != toolbox::Page::DebugSettings)
    return;

  const HeroTelemetrySnapshot snap = snapshot_copy();
  if (!snap.ready)
    return;

  if (!g_live.fullscreen_bg.obj && g_live.host_item.obj)
    try_attach_fullscreen_bg(snap);

  if (snap.generation == g_live.last_generation)
    return;
  g_live.last_generation = snap.generation;

  // Live-apply theme or custom wallpaper changes from Web Studio (:9080) or
  // Quick Drawer without requiring a Toolbox reopen.
  if (snap.palette_generation != g_live.last_palette_gen) {
    g_live.last_palette_gen = snap.palette_generation;
    const HeroPalette &pal = snap.palette;
    const AccentRgb &acc = pal.rgb;
    if (g_live.hero_bg_img.obj && !pal.bg_image.empty())
      load_image_async(g_live.hero_bg_img.obj, pal.bg_image);
    if (g_live.hero_scrim.obj)
      set_color(g_live.hero_scrim.obj, "Panel", "BackgroundColor", acc.card_r,
                acc.card_g, acc.card_b, acc.scrim_a);
    if (g_live.hero_rail.obj)
      set_color(g_live.hero_rail.obj, "Panel", "BackgroundColor", acc.ar,
                acc.ag, acc.ab, 0.98f);
    if (g_live.hero_theme_lbl.obj)
      set_label_text(g_live.hero_theme_lbl.obj, "Theme: " + pal.accent_name);
    if (g_live.fs_bg_img.obj && !pal.bg_image.empty())
      load_image_async(g_live.fs_bg_img.obj, pal.bg_image);
    if (g_live.fullscreen_bg.obj)
      set_color(g_live.fullscreen_bg.obj, "Panel", "BackgroundColor",
                acc.card_r, acc.card_g, acc.card_b, 0.92f);
    if (g_live.fs_bg_scrim.obj)
      set_color(g_live.fs_bg_scrim.obj, "Panel", "BackgroundColor", acc.card_r,
                acc.card_g, acc.card_b,
                std::clamp(acc.scrim_a + 0.24f, 0.22f, 0.68f));
    if (g_live.themed_root_panel.obj)
      set_color(g_live.themed_root_panel.obj, "Panel", "BackgroundColor",
                acc.card_r, acc.card_g, acc.card_b, 0.94f);
  }

  if (g_live.webui_lbl.obj) {
    const std::string webui = format_webui_line(snap);
    if (webui != g_live.last_webui) {
      set_label_text(g_live.webui_lbl.obj, webui);
      g_live.last_webui = webui;
    }
  }

  int peak_c = 50;
  float thermal_prog = 0.30f;
  const std::string thermal = format_thermal_line(snap, peak_c, thermal_prog);
  int t_bucket = 0;
  float tr = 0.20f, tg = 0.83f, tb = 0.60f;
  thermal_color(peak_c, t_bucket, tr, tg, tb);
  if (g_live.thermal_val_lbl.obj) {
    if (thermal != g_live.last_thermal) {
      set_label_text(g_live.thermal_val_lbl.obj, thermal);
      g_live.last_thermal = thermal;
    }
    if (t_bucket != g_live.last_thermal_bucket) {
      set_color(g_live.thermal_val_lbl.obj, "Label", "TextColor", tr, tg, tb,
                1.00f);
    }
  }
  if (g_live.thermal_bar.obj) {
    if (t_bucket != g_live.last_thermal_bucket) {
      set_color(g_live.thermal_bar.obj, "ProgressBar", "InnerBarColor", tr, tg,
                tb, 0.96f);
    }
    set_float(g_live.thermal_bar.obj, "ProgressBar", "Progress", thermal_prog);
  }
  g_live.last_thermal_bucket = t_bucket;

  if (g_live.cooling_val_lbl.obj) {
    const std::string cooling = format_cooling_line(snap);
    if (cooling != g_live.last_cooling) {
      set_label_text(g_live.cooling_val_lbl.obj, cooling);
      g_live.last_cooling = cooling;
    }
  }

  float ram_ratio = 0.25f;
  const std::string mem = format_memory_line(snap, ram_ratio);
  int m_bucket = 0;
  float mr = 0.20f, mg = 0.83f, mb = 0.60f;
  memory_color(snap.pt_free_pct, ram_ratio, m_bucket, mr, mg, mb);
  if (g_live.memory_val_lbl.obj) {
    if (mem != g_live.last_memory) {
      set_label_text(g_live.memory_val_lbl.obj, mem);
      g_live.last_memory = mem;
    }
    if (m_bucket != g_live.last_memory_bucket) {
      set_color(g_live.memory_val_lbl.obj, "Label", "TextColor", mr, mg, mb,
                1.00f);
    }
  }
  if (g_live.memory_bar.obj) {
    if (m_bucket != g_live.last_memory_bucket) {
      set_color(g_live.memory_bar.obj, "ProgressBar", "InnerBarColor", mr, mg,
                mb, 0.96f);
    }
    set_float(g_live.memory_bar.obj, "ProgressBar", "Progress", ram_ratio);
  }
  g_live.last_memory_bucket = m_bucket;
}

TelemetrySummary get_telemetry_summary(bool request_fast_poll) {
  ensure_poller_started();
  if (request_fast_poll) {
    g_fast_poll_until_ms.store(monotonic_ms() + 3000,
                               std::memory_order_relaxed);
  }
  const HeroTelemetrySnapshot snap = snapshot_copy();
  TelemetrySummary out{};
  out.ready = snap.ready;
  out.fw_text = snap.fw_text;
  out.ip_text = snap.ip_text;
  out.accent = snap.palette.accent_name;
  out.cpu_temp = snap.cpu_temp;
  out.soc_temp = snap.soc_temp;
  out.ssd_temp = snap.ssd_temp;
  out.fan_pct = snap.fan_pct;
  out.power_w = snap.power_w;
  out.ram_used_mb = snap.ram_used_mb;
  out.ram_total_mb = snap.ram_total_mb;
  out.pt_free_pct = snap.pt_free_pct;
  return out;
}

std::string current_accent() {
  ensure_poller_started();
  const HeroTelemetrySnapshot snap = snapshot_copy();
  return normalize_accent(snap.palette.accent_name);
}

bool set_accent(const std::string &accent) {
  ensure_poller_started();
  const std::string normalized = normalize_accent(accent);
  {
    std::lock_guard<std::mutex> lk(g_snap_mu);
    g_snap.palette.accent_name = normalized;
    g_snap.palette.rgb = accent_rgb(normalized);
    g_snap.generation += 1;
  }
  {
    std::lock_guard<std::mutex> lk(g_write_mu);
    g_pending_accent_write = normalized;
  }
  g_theme_dirty.store(true, std::memory_order_release);
  return true;
}

} // namespace max::shellui::toolbox_hero
