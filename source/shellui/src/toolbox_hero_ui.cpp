/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Obsidian Atelier Command Deck rendered at the top of the MaxHEN Toolbox
 * via <user_custom id="id_maxhen_hero_banner"/>.
 *
 * Layout (1300 x 236):
 *   - Obsidian glass canvas (#0A0D12) with 1px specular rim and 5px accent rail
 *   - Top band: MaxHEN emblem + wordmark + version/FW readout + WebUI URL
 *   - Bottom band: 3 live telemetry tiles (Thermal + bar, Cooling & Power,
 *     Memory & Page Table + bar)
 *   - Right column: Framed Web Studio QR card
 *
 * Threading:
 *   A dedicated background poller thread refreshes HeroTelemetrySnapshot at
 *   1 Hz while the Toolbox is visible (3 Hz idle backoff when detached).
 *   attach_panel() and poll_live_update() never perform blocking I/O or
 *   kernel telemetry syscalls on the ShellUI UI thread.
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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <string>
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
constexpr const char *kDefaultBannerPath = "/user/data/MaxHEN/hero_bg.png";
constexpr const char *kQrImagePath = "/user/data/MaxHEN/webui_qr.png";

constexpr float kDeckW = 1300.0f;
constexpr float kDeckH = 236.0f;

struct HeroPalette {
  float ar, ag, ab; // Primary accent
  float sr, sg, sb; // Soft accent
  float bg_alpha;
  std::string accent_name;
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
  HeroPalette palette{0.96f, 0.72f, 0.31f, 1.00f, 0.84f, 0.52f, 0.92f,
                      "amber", ""};
  uint64_t generation = 0;
};

struct LiveDeckHandles {
  bool attached = false;
  uint64_t last_generation = 0;

  MonoObject *webui_lbl = nullptr;
  uint32_t webui_h = 0;

  MonoObject *thermal_val_lbl = nullptr;
  uint32_t thermal_val_h = 0;
  MonoObject *thermal_bar = nullptr;
  uint32_t thermal_bar_h = 0;

  MonoObject *cooling_val_lbl = nullptr;
  uint32_t cooling_val_h = 0;

  MonoObject *memory_val_lbl = nullptr;
  uint32_t memory_val_h = 0;
  MonoObject *memory_bar = nullptr;
  uint32_t memory_bar_h = 0;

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
std::atomic<bool> g_theme_dirty{true};
pthread_t g_poller_thread{};

HeroPalette palette_for_accent(const std::string &accent, float bg_alpha,
                               const std::string &bg_image) {
  if (accent == "ps5")
    return {0.04f, 0.52f, 1.00f, 0.39f, 0.82f, 1.00f, bg_alpha, "ps5",
            bg_image};
  if (accent == "emerald")
    return {0.20f, 0.83f, 0.60f, 0.43f, 0.91f, 0.72f, bg_alpha, "emerald",
            bg_image};
  if (accent == "crimson")
    return {0.98f, 0.30f, 0.45f, 0.99f, 0.56f, 0.65f, bg_alpha, "crimson",
            bg_image};
  if (accent == "cyan" || accent == "ice")
    return {0.13f, 0.83f, 0.93f, 0.40f, 0.91f, 0.98f, bg_alpha, "cyan",
            bg_image};
  if (accent == "violet")
    return {0.75f, 0.52f, 0.99f, 0.84f, 0.68f, 0.99f, bg_alpha, "violet",
            bg_image};
  // Default: Solar Amber ("Obsidian Atelier")
  return {0.96f, 0.72f, 0.31f, 1.00f, 0.84f, 0.52f, bg_alpha, "amber",
          bg_image};
}

HeroPalette read_theme_config_from_disk() {
  std::string accent = "amber";
  float bg_alpha = 0.92f;
  std::string bg_image;

  const char *paths[] = {kThemePathUser, kThemePathData};
  for (const char *p : paths) {
    FILE *fp = std::fopen(p, "r");
    if (!fp)
      continue;
    char buf[256];
    while (std::fgets(buf, sizeof(buf), fp)) {
      std::string line(buf);
      while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
        line.pop_back();
      if (line.rfind("accent=", 0) == 0)
        accent = line.substr(7);
      else if (line.rfind("opacity=", 0) == 0) {
        const int pct = std::atoi(line.substr(8).c_str());
        if (pct >= 30 && pct <= 100)
          bg_alpha = static_cast<float>(pct) / 100.0f;
      } else if (line.rfind("banner=", 0) == 0) {
        bg_image = line.substr(7);
      }
    }
    std::fclose(fp);
    break;
  }

  if (bg_image.empty() && ::access(kDefaultBannerPath, R_OK) == 0)
    bg_image = kDefaultBannerPath;
  else if (!bg_image.empty() && ::access(bg_image.c_str(), R_OK) != 0)
    bg_image.clear();

  return palette_for_accent(accent, bg_alpha, bg_image);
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

  // Page-table headroom (vm=0, type=0 -> CPU page table) and RAM (type=2).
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

  {
    std::lock_guard<std::mutex> lk(g_snap_mu);
    if (g_theme_dirty.exchange(false, std::memory_order_acq_rel) ||
        !g_snap.ready) {
      next.palette = read_theme_config_from_disk();
    } else {
      next.palette = g_snap.palette;
    }
    next.generation = g_snap.generation + 1;
    g_snap = std::move(next);
  }
}

void *telemetry_poller_main(void *) {
  std::string cached_fw;
  while (!g_poller_stop.load(std::memory_order_acquire)) {
    const bool visible = g_panel_visible.load(std::memory_order_relaxed);
    const bool dirty = g_theme_dirty.load(std::memory_order_relaxed);
    if (visible || dirty || cached_fw.empty()) {
      collect_telemetry_once(cached_fw);
    }
    const int sleep_steps = visible ? 10 : 30; // 1.0s visible, 3.0s idle
    for (int i = 0;
         i < sleep_steps && !g_poller_stop.load(std::memory_order_acquire);
         ++i) {
      if (!visible && (g_panel_visible.load(std::memory_order_relaxed) ||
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

uint32_t pin_handle(MonoObject *obj) {
  return (obj && mono_gchandle_new) ? mono_gchandle_new(obj, /*pinned=*/1) : 0;
}

void free_handle(uint32_t &h, MonoObject *&obj) {
  if (h && mono_gchandle_free)
    mono_gchandle_free(h);
  h = 0;
  obj = nullptr;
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
    b = 0.37f; // Crimson (#F43F5E)
  } else if (peak_c >= 70) {
    bucket = 1;
    r = 0.96f;
    g = 0.72f;
    b = 0.31f; // Solar Amber (#F5B74F)
  } else {
    bucket = 0;
    r = 0.20f;
    g = 0.83f;
    b = 0.60f; // Emerald (#34D399)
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
                      const std::string &caption, float ar, float ag,
                      float ab) {
  MonoObject *tile =
      make_rect_panel(x, y, w, h, 0.07f, 0.09f, 0.13f, 0.90f); // #121722
  if (!tile)
    return;
  if (MonoObject *rim = make_rect_panel(0.0f, 0.0f, w, 1.0f, 1.0f, 1.0f, 1.0f,
                                        0.14f)) {
    append_child(tile, rim);
  }
  if (MonoObject *tick =
          make_rect_panel(0.0f, 1.0f, 3.0f, 22.0f, ar, ag, ab, 0.85f)) {
    append_child(tile, tick);
  }
  if (MonoObject *lbl = make_label(14.0f, 8.0f, w - 24.0f, 24.0f, caption,
                                   0.58f, 0.64f, 0.72f, 0.92f, 18, 600)) {
    append_child(tile, lbl);
  }
  append_child(card, tile);
}

} // namespace

void detach_panel() {
  g_panel_visible.store(false, std::memory_order_release);
  free_handle(g_live.webui_h, g_live.webui_lbl);
  free_handle(g_live.thermal_val_h, g_live.thermal_val_lbl);
  free_handle(g_live.thermal_bar_h, g_live.thermal_bar);
  free_handle(g_live.cooling_val_h, g_live.cooling_val_lbl);
  free_handle(g_live.memory_val_h, g_live.memory_val_lbl);
  free_handle(g_live.memory_bar_h, g_live.memory_bar);
  g_live = LiveDeckHandles{};
}

void shutdown() {
  detach_panel();
  if (g_poller_started.exchange(false, std::memory_order_acq_rel)) {
    g_poller_stop.store(true, std::memory_order_release);
    pthread_join(g_poller_thread, nullptr);
  }
}

void attach_panel(const std::string &element_id, MonoObject *item) {
  if (element_id != kCustomElementId || !item)
    return;

  detach_panel();
  ensure_poller_started();
  g_panel_visible.store(true, std::memory_order_release);

  const HeroTelemetrySnapshot snap = snapshot_copy();
  const HeroPalette &pal = snap.palette;

  MonoObject *card = make_rect_panel(0.0f, 0.0f, kDeckW, kDeckH, 0.04f, 0.05f,
                                     0.07f, pal.bg_alpha); // #0A0D12
  if (!card) {
    LOG_WARN("[toolbox_hero] UI3.Panel unavailable");
    return;
  }

  set_float(item, "Widget", "Width", kDeckW);
  set_float(item, "Widget", "Height", kDeckH);

  // Optional user custom banner image behind the obsidian glass scrim.
  if (!pal.bg_image.empty()) {
    if (MonoObject *bg_img = new_ui3_object("ImageBox")) {
      call_init_elements(bg_img, "ImageBox");
      set_float(bg_img, "Widget", "X", 0.0f);
      set_float(bg_img, "Widget", "Y", 0.0f);
      set_float(bg_img, "Widget", "Width", kDeckW);
      set_float(bg_img, "Widget", "Height", kDeckH);
      set_int(bg_img, "ImageBox", "ImageScaleType", 2);
      load_image_async(bg_img, pal.bg_image);
      append_child(card, bg_img);
    }
    if (MonoObject *scrim = make_rect_panel(0.0f, 0.0f, kDeckW, kDeckH, 0.04f,
                                            0.05f, 0.07f, 0.62f)) {
      append_child(card, scrim);
    }
  }

  // Architectural 5px accent rail + 1px specular top rim + subtle bottom rule.
  if (MonoObject *rail = make_rect_panel(0.0f, 0.0f, 5.0f, kDeckH, pal.ar,
                                         pal.ag, pal.ab, 0.98f)) {
    append_child(card, rail);
  }
  if (MonoObject *top_rim = make_rect_panel(5.0f, 0.0f, kDeckW - 5.0f, 1.0f,
                                            1.0f, 1.0f, 1.0f, 0.16f)) {
    append_child(card, top_rim);
  }
  if (MonoObject *bot_rim = make_rect_panel(5.0f, kDeckH - 1.0f, kDeckW - 5.0f,
                                            1.0f, pal.ar, pal.ag, pal.ab,
                                            0.32f)) {
    append_child(card, bot_rim);
  }

  // Top Band: Emblem (78x78) + Brand Wordmark + Version/FW + Web Studio URL.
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
                                     0.97f, 0.98f, 0.99f, 1.00f, 34, 800)) {
    append_child(card, brand);
  }
  const std::string ver_fw =
      std::string(MAXHEN_VERSION) + "   " + snap.fw_text;
  if (MonoObject *ver = make_label(122.0f, 64.0f, 460.0f, 30.0f, ver_fw, pal.sr,
                                   pal.sg, pal.sb, 0.95f, 20, 600)) {
    append_child(card, ver);
  }

  const std::string webui_str = format_webui_line(snap);
  if (MonoObject *webui = make_label(600.0f, 32.0f, 510.0f, 34.0f, webui_str,
                                     0.86f, 0.90f, 0.95f, 0.95f, 21, 500)) {
    append_child(card, webui);
    g_live.webui_lbl = webui;
    g_live.webui_h = pin_handle(webui);
    g_live.last_webui = webui_str;
  }
  if (MonoObject *hint =
          make_label(600.0f, 68.0f, 510.0f, 26.0f,
                     "Quick Menu: Hold L1 + R1 + Options", 0.58f, 0.64f, 0.72f,
                     0.90f, 18, 400)) {
    append_child(card, hint);
  }

  // Bottom Band: 3 Elevated Telemetry Tiles (each 346 x 102, 16px gap).
  constexpr float kTileY = 114.0f;
  constexpr float kTileW = 346.0f;
  constexpr float kTileH = 102.0f;
  constexpr float kGap = 16.0f;
  constexpr float kTile1X = 26.0f;
  constexpr float kTile2X = kTile1X + kTileW + kGap;
  constexpr float kTile3X = kTile2X + kTileW + kGap;

  // Tile 1: Thermal + ProgressBar
  build_tile_frame(card, kTile1X, kTileY, kTileW, kTileH, "Thermal", pal.ar,
                   pal.ag, pal.ab);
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
    g_live.thermal_val_lbl = t_lbl;
    g_live.thermal_val_h = pin_handle(t_lbl);
    g_live.last_thermal = thermal_str;
    g_live.last_thermal_bucket = t_bucket;
  }
  if (MonoObject *t_bar =
          make_progress_bar(kTile1X + 14.0f, kTileY + 78.0f, kTileW - 28.0f,
                            10.0f, thermal_prog, tr, tg, tb)) {
    append_child(card, t_bar);
    g_live.thermal_bar = t_bar;
    g_live.thermal_bar_h = pin_handle(t_bar);
  }

  // Tile 2: Cooling & Power
  build_tile_frame(card, kTile2X, kTileY, kTileW, kTileH, "Cooling & Power",
                   pal.ar, pal.ag, pal.ab);
  const std::string cooling_str = format_cooling_line(snap);
  if (MonoObject *c_lbl =
          make_label(kTile2X + 14.0f, kTileY + 36.0f, kTileW - 28.0f, 32.0f,
                     cooling_str, 0.97f, 0.98f, 0.99f, 1.00f, 22, 700)) {
    append_child(card, c_lbl);
    g_live.cooling_val_lbl = c_lbl;
    g_live.cooling_val_h = pin_handle(c_lbl);
    g_live.last_cooling = cooling_str;
  }
  if (MonoObject *c_sub = make_label(
          kTile2X + 14.0f, kTileY + 72.0f, kTileW - 28.0f, 22.0f,
          "Accent theme: " + pal.accent_name, 0.58f, 0.64f, 0.72f, 0.88f, 17,
          400)) {
    append_child(card, c_sub);
  }

  // Tile 3: Memory & Page Table + ProgressBar
  build_tile_frame(card, kTile3X, kTileY, kTileW, kTileH, "Memory & Page Table",
                   pal.ar, pal.ag, pal.ab);
  float ram_ratio = 0.25f;
  const std::string mem_str = format_memory_line(snap, ram_ratio);
  int m_bucket = 0;
  float mr = 0.20f, mg = 0.83f, mb = 0.60f;
  memory_color(snap.pt_free_pct, ram_ratio, m_bucket, mr, mg, mb);
  if (MonoObject *m_lbl =
          make_label(kTile3X + 14.0f, kTileY + 36.0f, kTileW - 28.0f, 32.0f,
                     mem_str, mr, mg, mb, 1.00f, 22, 700)) {
    append_child(card, m_lbl);
    g_live.memory_val_lbl = m_lbl;
    g_live.memory_val_h = pin_handle(m_lbl);
    g_live.last_memory = mem_str;
    g_live.last_memory_bucket = m_bucket;
  }
  if (MonoObject *m_bar =
          make_progress_bar(kTile3X + 14.0f, kTileY + 78.0f, kTileW - 28.0f,
                            10.0f, ram_ratio, mr, mg, mb)) {
    append_child(card, m_bar);
    g_live.memory_bar = m_bar;
    g_live.memory_bar_h = pin_handle(m_bar);
  }

  // Right Column: Framed Web Studio QR Card (150 x 196).
  constexpr float kQrCardX = 1126.0f;
  constexpr float kQrCardY = 20.0f;
  constexpr float kQrCardW = 150.0f;
  constexpr float kQrCardH = 196.0f;
  if (MonoObject *qr_card = make_rect_panel(kQrCardX, kQrCardY, kQrCardW,
                                            kQrCardH, 0.07f, 0.09f, 0.13f,
                                            0.92f)) {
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
                                       pal.sr, pal.sg, pal.sb, 0.92f, 17,
                                       600)) {
      append_child(qr_card, q_cap);
    }
    append_child(card, qr_card);
  }

  g_live.attached = true;
  g_live.last_generation = snap.generation;
  append_child(item, card);
}

void poll_live_update() {
  if (!g_live.attached)
    return;
  if (g_ui.active_page != toolbox::Page::DebugSettings)
    return;

  const HeroTelemetrySnapshot snap = snapshot_copy();
  if (!snap.ready || snap.generation == g_live.last_generation)
    return;
  g_live.last_generation = snap.generation;

  if (g_live.webui_lbl) {
    const std::string webui = format_webui_line(snap);
    if (webui != g_live.last_webui) {
      set_label_text(g_live.webui_lbl, webui);
      g_live.last_webui = webui;
    }
  }

  int peak_c = 50;
  float thermal_prog = 0.30f;
  const std::string thermal = format_thermal_line(snap, peak_c, thermal_prog);
  int t_bucket = 0;
  float tr = 0.20f, tg = 0.83f, tb = 0.60f;
  thermal_color(peak_c, t_bucket, tr, tg, tb);
  if (g_live.thermal_val_lbl) {
    if (thermal != g_live.last_thermal) {
      set_label_text(g_live.thermal_val_lbl, thermal);
      g_live.last_thermal = thermal;
    }
    if (t_bucket != g_live.last_thermal_bucket) {
      set_color(g_live.thermal_val_lbl, "Label", "TextColor", tr, tg, tb,
                1.00f);
    }
  }
  if (g_live.thermal_bar) {
    if (t_bucket != g_live.last_thermal_bucket) {
      set_color(g_live.thermal_bar, "ProgressBar", "InnerBarColor", tr, tg, tb,
                0.96f);
    }
    set_float(g_live.thermal_bar, "ProgressBar", "Progress", thermal_prog);
  }
  g_live.last_thermal_bucket = t_bucket;

  if (g_live.cooling_val_lbl) {
    const std::string cooling = format_cooling_line(snap);
    if (cooling != g_live.last_cooling) {
      set_label_text(g_live.cooling_val_lbl, cooling);
      g_live.last_cooling = cooling;
    }
  }

  float ram_ratio = 0.25f;
  const std::string mem = format_memory_line(snap, ram_ratio);
  int m_bucket = 0;
  float mr = 0.20f, mg = 0.83f, mb = 0.60f;
  memory_color(snap.pt_free_pct, ram_ratio, m_bucket, mr, mg, mb);
  if (g_live.memory_val_lbl) {
    if (mem != g_live.last_memory) {
      set_label_text(g_live.memory_val_lbl, mem);
      g_live.last_memory = mem;
    }
    if (m_bucket != g_live.last_memory_bucket) {
      set_color(g_live.memory_val_lbl, "Label", "TextColor", mr, mg, mb, 1.00f);
    }
  }
  if (g_live.memory_bar) {
    if (m_bucket != g_live.last_memory_bucket) {
      set_color(g_live.memory_bar, "ProgressBar", "InnerBarColor", mr, mg, mb,
                0.96f);
    }
    set_float(g_live.memory_bar, "ProgressBar", "Progress", ram_ratio);
  }
  g_live.last_memory_bucket = m_bucket;
}

std::string current_accent() {
  const HeroTelemetrySnapshot snap = snapshot_copy();
  if (snap.ready && !snap.palette.accent_name.empty())
    return snap.palette.accent_name;
  return read_theme_config_from_disk().accent_name;
}

TelemetrySummary get_telemetry_summary(bool request_fast_poll) {
  ensure_poller_started();
  if (request_fast_poll)
    g_panel_visible.store(true, std::memory_order_relaxed);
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

bool set_accent(const std::string &accent) {
  std::string normalized = accent;
  if (normalized != "amber" && normalized != "ps5" &&
      normalized != "emerald" && normalized != "crimson" &&
      normalized != "cyan") {
    normalized = "amber";
  }

  // Preserve existing opacity/banner lines if present.
  std::string opacity_line = "opacity=92";
  std::string banner_line;
  if (FILE *fp = std::fopen(kThemePathUser, "r")) {
    char buf[256];
    while (std::fgets(buf, sizeof(buf), fp)) {
      std::string line(buf);
      while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
        line.pop_back();
      if (line.rfind("opacity=", 0) == 0)
        opacity_line = line;
      else if (line.rfind("banner=", 0) == 0)
        banner_line = line;
    }
    std::fclose(fp);
  }

  std::string content = "accent=" + normalized + "\n" + opacity_line + "\n";
  if (!banner_line.empty())
    content += banner_line + "\n";

  const bool ok =
      write_file_atomic(kThemePathUser, content.data(), content.size());
  if (ok) {
    g_theme_dirty.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(g_snap_mu);
    g_snap.palette = palette_for_accent(normalized, g_snap.palette.bg_alpha,
                                        g_snap.palette.bg_image);
    g_snap.generation += 1;
  }
  return ok;
}

} // namespace max::shellui::toolbox_hero
