/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Music Focus Mode UI3 panel: displays Remote Music album art and track
 * metadata inside the Legacy Settings <user_custom id="id_music_focus_art">
 * placeholder without risking crashes if a UI3 image API is unavailable.
 */

#include "music_focus_ui.hpp"

#include "external_symbols.hpp"
#include "shellui_runtime.hpp"

#include <max/log.h>

#include <cstdio>
#include <string>
#include <unistd.h>

namespace max::shellui::music_focus {
namespace {

constexpr const char *kPuiUi3Namespace = "Sce.PlayStation.PUI.UI3";
constexpr const char *kCustomElementId = "id_music_focus_art";
constexpr const char *kFallbackIconPath = "/user/data/MaxHEN/assets/maxhen.png";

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

bool set_label_text(MonoObject *label, const std::string &text) {
  MonoDomain *domain = current_domain();
  if (!domain || !mono_string_new)
    return false;
  MonoString *s = mono_string_new(domain, text.c_str());
  return s && set_prop(label, "Label", "Text", s);
}

bool append_child(MonoObject *parent, MonoObject *child) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !parent || !child || !mono_class_from_name ||
      !mono_method_desc_new || !mono_method_desc_search_in_class ||
      !mono_method_desc_free || !mono_runtime_invoke) {
    return false;
  }
  MonoClass *widget_class =
      mono_class_from_name(pui, kPuiUi3Namespace, "Widget");
  MonoMethodDesc *desc = mono_method_desc_new(
      ":AppendChild(Sce.PlayStation.PUI.UI3.Widget)", 1);
  MonoMethod *method = (widget_class && desc)
                           ? mono_method_desc_search_in_class(desc, widget_class)
                           : nullptr;
  if (desc)
    mono_method_desc_free(desc);
  if (!method)
    return false;
  void *args[] = {child};
  MonoObject *exc = nullptr;
  mono_runtime_invoke(method, parent, args, &exc);
  return exc == nullptr;
}

MonoObject *load_image_asset(const std::string &path) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *domain = current_domain();
  if (!pui || !domain || path.empty() || !mono_class_from_name ||
      !mono_object_new || !mono_method_desc_new ||
      !mono_method_desc_search_in_class || !mono_method_desc_free ||
      !mono_runtime_invoke || !mono_string_new) {
    return nullptr;
  }

  MonoClass *asset_class =
      mono_class_from_name(pui, kPuiUi3Namespace, "ImageAsset");
  if (!asset_class)
    return nullptr;

  MonoMethodDesc *ctor_desc = mono_method_desc_new(":.ctor(string)", 1);
  MonoMethod *ctor =
      ctor_desc ? mono_method_desc_search_in_class(ctor_desc, asset_class)
                : nullptr;
  if (ctor_desc)
    mono_method_desc_free(ctor_desc);
  if (!ctor)
    return nullptr;

  MonoObject *asset = mono_object_new(domain, asset_class);
  MonoString *uri = mono_string_new(domain, path.c_str());
  if (!asset || !uri)
    return nullptr;

  void *args[] = {uri};
  MonoObject *exc = nullptr;
  mono_runtime_invoke(ctor, asset, args, &exc);
  if (exc) {
    LOG_WARN("[music_focus] ImageAsset(%s) threw", path.c_str());
    return nullptr;
  }
  return asset;
}

MonoObject *make_label(float x, float y, float w, float h,
                       const std::string &text) {
  MonoObject *lbl = new_ui3_object("Label");
  if (!lbl)
    return nullptr;
  set_float(lbl, "Widget", "X", x);
  set_float(lbl, "Widget", "Y", y);
  set_float(lbl, "Widget", "Width", w);
  set_float(lbl, "Widget", "Height", h);
  set_label_text(lbl, text);
  return lbl;
}

} // namespace

NowPlayingInfo read_now_playing() {
  NowPlayingInfo info;
  const char *paths[] = {"/user/data/MaxHEN/now_playing.txt",
                         "/data/MaxHEN/now_playing.txt"};
  FILE *fp = nullptr;
  for (const char *p : paths) {
    fp = std::fopen(p, "r");
    if (fp)
      break;
  }
  if (!fp)
    return info;

  std::string *fields[4] = {&info.title, &info.artist, &info.album,
                            &info.cover_path};
  char buf[512];
  for (int i = 0; i < 4 && std::fgets(buf, sizeof(buf), fp); ++i) {
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
      s.pop_back();
    *fields[i] = std::move(s);
  }
  std::fclose(fp);

  if (!info.cover_path.empty() && info.cover_path.rfind("/data/", 0) == 0) {
    const std::string user_path = "/user" + info.cover_path;
    if (::access(user_path.c_str(), R_OK) == 0)
      info.cover_path = user_path;
  }
  if (info.cover_path.empty() || ::access(info.cover_path.c_str(), R_OK) != 0) {
    info.cover_path.clear();
    const char *cover_candidates[] = {
        "/user/data/MaxHEN/now_playing_cover.png",
        "/user/data/MaxHEN/now_playing_cover.jpg",
        "/data/MaxHEN/now_playing_cover.png",
        "/data/MaxHEN/now_playing_cover.jpg",
    };
    for (const char *c : cover_candidates) {
      if (::access(c, R_OK) == 0) {
        info.cover_path = c;
        break;
      }
    }
  }
  LOG_INFO("[music_focus] read_now_playing title='%s' artist='%s' cover='%s'",
           info.title.c_str(), info.artist.c_str(), info.cover_path.c_str());
  return info;
}

void attach_panel(const std::string &element_id, MonoObject *item) {
  if (element_id != kCustomElementId || !item)
    return;

  MonoObject *panel = new_ui3_object("Panel");
  if (!panel) {
    LOG_WARN("[music_focus] UI3.Panel unavailable");
    return;
  }
  set_float(panel, "Widget", "Width", 1120.0f);
  set_float(panel, "Widget", "Height", 340.0f);

  const NowPlayingInfo np = read_now_playing();
  const std::string art_path =
      np.cover_path.empty() ? std::string(kFallbackIconPath) : np.cover_path;

  if (MonoObject *img_box = new_ui3_object("ImageBox")) {
    set_float(img_box, "Widget", "X", 32.0f);
    set_float(img_box, "Widget", "Y", 20.0f);
    set_float(img_box, "Widget", "Width", 300.0f);
    set_float(img_box, "Widget", "Height", 300.0f);
    if (MonoObject *asset = load_image_asset(art_path)) {
      if (!set_prop(img_box, "ImageBox", "Image", asset))
        LOG_WARN("[music_focus] ImageBox.Image setter failed");
    }
    append_child(panel, img_box);
  }

  const std::string title =
      np.title.empty() ? "No Track Playing" : np.title;
  std::string sub;
  if (!np.artist.empty() && !np.album.empty())
    sub = np.artist + " — " + np.album;
  else if (!np.artist.empty())
    sub = np.artist;
  else if (!np.album.empty())
    sub = np.album;
  else
    sub = "Start playback from http://<PS5-IP>:9080 -> Remote Music";

  if (MonoObject *l1 = make_label(364.0f, 52.0f, 720.0f, 56.0f, title))
    append_child(panel, l1);
  if (MonoObject *l2 = make_label(364.0f, 124.0f, 720.0f, 48.0f, sub))
    append_child(panel, l2);
  if (MonoObject *l3 = make_label(
          364.0f, 196.0f, 720.0f, 44.0f,
          "Silent Mode Active — Home & Game-Tile BGM Muted")) {
    append_child(panel, l3);
  }

  if (!append_child(item, panel))
    LOG_WARN("[music_focus] failed to append Music Focus panel");
}

} // namespace max::shellui::music_focus
