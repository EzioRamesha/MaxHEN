/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Modern Dark Glass + Cyan/Gold Hero Dashboard banner rendered at the top of
 * the MaxHEN Toolbox via <user_custom id="id_maxhen_hero_banner"/>.
 */

#include "toolbox_hero_ui.hpp"

#include "external_symbols.hpp"
#include "shellui_runtime.hpp"

#include <max/log.h>
#include <max/net.h>
#include <max/version.h>

#include <cstdio>
#include <string>
#include <unistd.h>

extern "C" {
int sceKernelGetCpuTemperature(int *cputemp);
int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);
}

MonoObject *CreateUIColor(float r, float g, float b, float a);

namespace max::shellui::toolbox_hero {
namespace {

constexpr const char *kPuiUi3Namespace = "Sce.PlayStation.PUI.UI3";
constexpr const char *kCustomElementId = "id_maxhen_hero_banner";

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

bool set_color(MonoObject *obj, const char *class_name, const char *prop_name,
               float r, float g, float b, float a) {
  MonoObject *col = CreateUIColor(r, g, b, a);
  return col ? set_prop(obj, class_name, prop_name, col) : false;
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
                       float a) {
  MonoObject *lbl = new_ui3_object("Label");
  MonoDomain *domain = current_domain();
  if (!lbl || !domain || !mono_string_new)
    return nullptr;
  set_float(lbl, "Widget", "X", x);
  set_float(lbl, "Widget", "Y", y);
  set_float(lbl, "Widget", "Width", w);
  set_float(lbl, "Widget", "Height", h);
  MonoString *ms = mono_string_new(domain, text.c_str());
  if (ms)
    set_prop(lbl, "Label", "Text", ms);
  set_color(lbl, "Label", "TextColor", r, g, b, a);
  return lbl;
}

void try_load_logo(MonoObject *img_box) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *domain = current_domain();
  if (!pui || !domain || !img_box || !mono_class_from_name ||
      !mono_class_get_method_from_name || !mono_runtime_invoke ||
      !mono_string_new) {
    return;
  }
  const char *candidates[] = {
      "/user/data/MaxHEN/maxhen.png",
      "/user/data/MaxHEN/assets/icon_xml_about.png",
  };
  const char *chosen = nullptr;
  for (const char *c : candidates) {
    if (::access(c, R_OK) == 0) {
      chosen = c;
      break;
    }
  }
  if (!chosen)
    return;
  MonoClass *img_cls =
      mono_class_from_name(pui, kPuiUi3Namespace, "ImageBox");
  MonoMethod *load_async =
      img_cls ? mono_class_get_method_from_name(img_cls, "LoadAsync", 1)
              : nullptr;
  if (!load_async)
    return;
  MonoString *uri = mono_string_new(domain, chosen);
  if (!uri)
    return;
  void *args[] = {uri};
  MonoObject *exc = nullptr;
  mono_runtime_invoke(load_async, img_box, args, &exc);
}

std::string build_status_line() {
  OrbisKernelSwVersion sw{};
  sw.pad0 = sizeof(sw);
  std::string fw = "PS5";
  if (sceKernelGetProsperoSystemSwVersion &&
      sceKernelGetProsperoSystemSwVersion(&sw) == 0 && sw.version != 0) {
    const unsigned maj = (sw.version >> 24) & 0xFFu;
    const unsigned min = (sw.version >> 16) & 0xFFu;
    char fbuf[32];
    std::snprintf(fbuf, sizeof(fbuf), "FW %X.%02X", maj, min);
    fw = fbuf;
  }

  char ip[64] = {};
  if (max_net_get_ip_address(ip, sizeof(ip)) != 0 || ip[0] == '\0')
    std::snprintf(ip, sizeof(ip), "Offline");

  int cpu = 0, soc = 0;
  (void)sceKernelGetCpuTemperature(&cpu);
  (void)sceKernelGetSocSensorTemperature(0, &soc);

  char line[192];
  std::snprintf(line, sizeof(line),
                "%s   •   WebUI http://%s:9080/   •   CPU %d°C  SoC %d°C",
                fw.c_str(), ip, cpu, soc);
  return line;
}

struct HeroPalette {
  float ar, ag, ab;
  float sr, sg, sb;
  float bg_alpha;
  std::string bg_image;
};

HeroPalette load_hero_palette() {
  std::string accent = "cyan";
  float bg_alpha = 0.90f;
  std::string bg_image;
  const char *paths[] = {"/user/data/MaxHEN/hero_theme.cfg",
                         "/data/MaxHEN/hero_theme.cfg"};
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
        if (pct >= 20 && pct <= 100)
          bg_alpha = static_cast<float>(pct) / 100.0f;
      } else if (line.rfind("banner=", 0) == 0) {
        bg_image = line.substr(7);
      }
    }
    std::fclose(fp);
    break;
  }
  if (bg_image.empty() && ::access("/user/data/MaxHEN/hero_bg.png", R_OK) == 0)
    bg_image = "/user/data/MaxHEN/hero_bg.png";

  if (accent == "crimson")
    return {0.98f, 0.30f, 0.45f, 0.99f, 0.56f, 0.65f, bg_alpha, bg_image};
  if (accent == "emerald")
    return {0.20f, 0.83f, 0.60f, 0.43f, 0.91f, 0.72f, bg_alpha, bg_image};
  if (accent == "amber" || accent == "gold")
    return {0.98f, 0.75f, 0.14f, 0.99f, 0.84f, 0.40f, bg_alpha, bg_image};
  if (accent == "violet")
    return {0.75f, 0.52f, 0.99f, 0.84f, 0.68f, 0.99f, bg_alpha, bg_image};
  if (accent == "ps5")
    return {0.00f, 0.60f, 1.00f, 0.38f, 0.75f, 1.00f, bg_alpha, bg_image};
  return {0.14f, 0.82f, 0.96f, 0.28f, 0.88f, 0.98f, bg_alpha, bg_image};
}

} // namespace

void attach_panel(const std::string &element_id, MonoObject *item) {
  if (element_id != kCustomElementId || !item)
    return;

  const HeroPalette pal = load_hero_palette();
  MonoObject *card = make_rect_panel(0.0f, 0.0f, 1300.0f, 188.0f, 0.06f, 0.09f,
                                     0.15f, pal.bg_alpha);
  if (!card) {
    LOG_WARN("[toolbox_hero] UI3.Panel unavailable");
    return;
  }

  set_float(item, "Widget", "Width", 1300.0f);
  set_float(item, "Widget", "Height", 188.0f);

  // Optional custom background banner image (/user/data/MaxHEN/hero_bg.png).
  if (!pal.bg_image.empty() && ::access(pal.bg_image.c_str(), R_OK) == 0) {
    if (MonoObject *bg_img = new_ui3_object("ImageBox")) {
      call_init_elements(bg_img, "ImageBox");
      set_float(bg_img, "Widget", "X", 0.0f);
      set_float(bg_img, "Widget", "Y", 0.0f);
      set_float(bg_img, "Widget", "Width", 1300.0f);
      set_float(bg_img, "Widget", "Height", 188.0f);
      set_int(bg_img, "ImageBox", "ImageScaleType", 2);
      MonoImage *pui = max::shellui::runtime().mono.pui_img;
      MonoDomain *dom = current_domain();
      MonoClass *cls = pui ? mono_class_from_name(pui, kPuiUi3Namespace, "ImageBox") : nullptr;
      MonoMethod *la = cls ? mono_class_get_method_from_name(cls, "LoadAsync", 1) : nullptr;
      if (la && dom && mono_string_new) {
        MonoString *u = mono_string_new(dom, pal.bg_image.c_str());
        void *a[] = {u};
        MonoObject *exc = nullptr;
        if (u)
          mono_runtime_invoke(la, bg_img, a, &exc);
      }
      append_child(card, bg_img);
    }
  }

  // Dynamic accent left bar + top/bottom glass borders.
  if (MonoObject *bar = make_rect_panel(0.0f, 0.0f, 6.0f, 188.0f, pal.ar, pal.ag,
                                        pal.ab, 0.98f)) {
    append_child(card, bar);
  }
  if (MonoObject *top_line = make_rect_panel(6.0f, 0.0f, 1294.0f, 2.0f, pal.ar,
                                             pal.ag, pal.ab, 0.45f)) {
    append_child(card, top_line);
  }
  if (MonoObject *bot_line = make_rect_panel(6.0f, 186.0f, 1294.0f, 2.0f, 0.96f,
                                             0.76f, 0.24f, 0.35f)) {
    append_child(card, bot_line);
  }

  // MaxHEN emblem.
  if (MonoObject *img_box = new_ui3_object("ImageBox")) {
    call_init_elements(img_box, "ImageBox");
    set_float(img_box, "Widget", "X", 30.0f);
    set_float(img_box, "Widget", "Y", 28.0f);
    set_float(img_box, "Widget", "Width", 132.0f);
    set_float(img_box, "Widget", "Height", 132.0f);
    set_int(img_box, "ImageBox", "ImageScaleType", 1); // AspectInside
    try_load_logo(img_box);
    append_child(card, img_box);
  }

  // Title + version badge + live telemetry + Quick Menu hint (leaving right side for QR).
  if (MonoObject *title = make_label(
          190.0f, 24.0f, 920.0f, 44.0f,
          std::string("MaxHEN Toolbox  •  ") + MAXHEN_VERSION, 0.96f, 0.98f,
          1.00f, 1.00f)) {
    append_child(card, title);
  }
  if (MonoObject *status = make_label(190.0f, 78.0f, 920.0f, 38.0f,
                                      build_status_line(), pal.sr, pal.sg,
                                      pal.sb, 0.98f)) {
    append_child(card, status);
  }
  if (MonoObject *hint = make_label(
          190.0f, 124.0f, 920.0f, 34.0f,
          "Quick Menu: Hold L1 + R1 + Options   •   Scan QR -> Phone WebUI",
          0.74f, 0.80f, 0.88f, 0.85f)) {
    append_child(card, hint);
  }

  // Scannable WebUI QR code (/user/data/MaxHEN/webui_qr.png) on the right.
  if (::access("/user/data/MaxHEN/webui_qr.png", R_OK) == 0) {
    if (MonoObject *qr_box = new_ui3_object("ImageBox")) {
      call_init_elements(qr_box, "ImageBox");
      set_float(qr_box, "Widget", "X", 1140.0f);
      set_float(qr_box, "Widget", "Y", 28.0f);
      set_float(qr_box, "Widget", "Width", 132.0f);
      set_float(qr_box, "Widget", "Height", 132.0f);
      set_int(qr_box, "ImageBox", "ImageScaleType", 1);
      MonoImage *pui = max::shellui::runtime().mono.pui_img;
      MonoDomain *dom = current_domain();
      MonoClass *cls =
          pui ? mono_class_from_name(pui, kPuiUi3Namespace, "ImageBox")
              : nullptr;
      MonoMethod *la =
          cls ? mono_class_get_method_from_name(cls, "LoadAsync", 1) : nullptr;
      if (la && dom && mono_string_new) {
        MonoString *u = mono_string_new(dom, "/user/data/MaxHEN/webui_qr.png");
        void *a[] = {u};
        MonoObject *exc = nullptr;
        if (u)
          mono_runtime_invoke(la, qr_box, a, &exc);
      }
      append_child(card, qr_box);
    }
  }

  append_child(item, card);
}

} // namespace max::shellui::toolbox_hero
