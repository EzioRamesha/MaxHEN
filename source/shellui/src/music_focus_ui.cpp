/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Music Focus Mode UI3 Music Player Hero Card:
 * Legacy Settings UserCustomElementUI.Reset passes a Sce.PlayStation.PUI.UI3
 * ListPanelItem. This builds a pure UI3 Panel with Track Title/Artist/Album on
 * the LEFT and 312x312 Album Art on the RIGHT, and updates live every ~1s when
 * /data/MaxHEN/now_playing.txt or the cover image changes.
 */

#include "music_focus_ui.hpp"

#include "external_symbols.hpp"
#include "shellui_runtime.hpp"

#include <max/log.h>

#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace max::shellui::music_focus {
namespace {

constexpr const char *kPuiUi3Namespace = "Sce.PlayStation.PUI.UI3";
constexpr const char *kCustomElementId = "id_music_focus_art";
constexpr const char *kFallbackIconPath = "/user/data/MaxHEN/maxhen.png";

struct LiveMusicPanel {
  MonoObject *title_obj = nullptr;
  MonoObject *artist_obj = nullptr;
  MonoObject *album_obj = nullptr;
  MonoObject *img_obj = nullptr;
  uint32_t title_handle = 0;
  uint32_t artist_handle = 0;
  uint32_t album_handle = 0;
  uint32_t img_handle = 0;
  std::string last_title;
  std::string last_artist;
  std::string last_album;
  std::string last_art_path;
  int64_t last_cover_mtime = 0;
};

LiveMusicPanel g_live{};

void free_handle(uint32_t &h, MonoObject *&obj) {
  if (h && mono_gchandle_free)
    mono_gchandle_free(h);
  h = 0;
  obj = nullptr;
}

uint32_t pin_handle(MonoObject *obj) {
  return (obj && mono_gchandle_new) ? mono_gchandle_new(obj, /*pinned=*/1) : 0;
}

int64_t file_mtime(const std::string &p) {
  if (p.empty())
    return 0;
  struct stat st {};
  return (::stat(p.c_str(), &st) == 0) ? static_cast<int64_t>(st.st_mtime) : 0;
}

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

bool set_label_text(MonoObject *label, const std::string &text) {
  MonoDomain *domain = current_domain();
  if (!label || !domain || !mono_string_new)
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

  // ImageAsset lives in Sce.PlayStation.PUI (root PUI namespace) on PS5.
  MonoClass *asset_class =
      mono_class_from_name(pui, "Sce.PlayStation.PUI", "ImageAsset");
  if (!asset_class)
    asset_class = mono_class_from_name(pui, "Sce.PlayStation.PUI.UI2", "ImageAsset");
  if (!asset_class)
    asset_class = mono_class_from_name(pui, kPuiUi3Namespace, "ImageAsset");
  if (!asset_class) {
    LOG_WARN("[music_focus] ImageAsset class not found in PUI");
    return nullptr;
  }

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
    LOG_WARN("[music_focus] UI3.ImageAsset(%s) threw", path.c_str());
    return nullptr;
  }
  return asset;
}

bool load_image_into_box(MonoObject *img_box, const std::string &path) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *domain = current_domain();
  if (!pui || !domain || !img_box || path.empty() || !mono_class_from_name ||
      !mono_class_get_method_from_name || !mono_runtime_invoke ||
      !mono_string_new) {
    return false;
  }
  MonoClass *img_cls =
      mono_class_from_name(pui, kPuiUi3Namespace, "ImageBox");
  if (!img_cls)
    return false;

  // Proven PS5 PUI path: ImageBox.LoadAsync(string) decodes & uploads GPU texture.
  if (MonoMethod *load_async =
          mono_class_get_method_from_name(img_cls, "LoadAsync", 1)) {
    MonoString *uri = mono_string_new(domain, path.c_str());
    if (uri) {
      void *args[] = {uri};
      MonoObject *exc = nullptr;
      mono_runtime_invoke(load_async, img_box, args, &exc);
      if (!exc) {
        LOG_INFO("[music_focus] UI3.ImageBox.LoadAsync(%s) ok", path.c_str());
        return true;
      }
      LOG_WARN("[music_focus] UI3.ImageBox.LoadAsync(%s) threw", path.c_str());
    }
  }

  // Fallback to ImageAsset setter if LoadAsync is unavailable.
  if (MonoObject *asset = load_image_asset(path)) {
    if (set_prop(img_box, "ImageBox", "Image", asset)) {
      LOG_INFO("[music_focus] UI3.ImageBox.Image fallback ok: %s",
               path.c_str());
      return true;
    }
  }
  return false;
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

bool set_bool(MonoObject *obj, const char *class_name, const char *prop_name,
              bool val) {
  return set_prop(obj, class_name, prop_name, &val);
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
  return info;
}

void detach_panel() {
  free_handle(g_live.title_handle, g_live.title_obj);
  free_handle(g_live.artist_handle, g_live.artist_obj);
  free_handle(g_live.album_handle, g_live.album_obj);
  free_handle(g_live.img_handle, g_live.img_obj);
  g_live.last_title.clear();
  g_live.last_artist.clear();
  g_live.last_album.clear();
  g_live.last_art_path.clear();
  g_live.last_cover_mtime = 0;
}

void attach_panel(const std::string &element_id, MonoObject *item) {
  if (element_id != kCustomElementId || !item)
    return;

  detach_panel();

  MonoObject *panel = new_ui3_object("Panel");
  if (!panel) {
    LOG_WARN("[music_focus] UI3.Panel unavailable");
    return;
  }
  set_float(item, "Widget", "Width", 1300.0f);
  set_float(item, "Widget", "Height", 560.0f);
  set_float(panel, "Widget", "Width", 1300.0f);
  set_float(panel, "Widget", "Height", 560.0f);

  const NowPlayingInfo np = read_now_playing();
  const std::string title =
      np.title.empty() ? "No Track Playing" : np.title;
  const std::string artist =
      np.artist.empty() ? "MaxHEN Remote Music Player" : np.artist;
  const std::string album =
      np.album.empty() ? "Open WebUI Studio (:9080) -> Remote Music" : np.album;

  // LEFT side: Now Playing Music Player metadata (x=36..720)
  if (MonoObject *badge = make_label(
          36.0f, 44.0f, 680.0f, 44.0f,
          "NOW PLAYING  •  MUSIC FOCUS (LIVE)")) {
    append_child(panel, badge);
  }
  if (MonoObject *l_title = make_label(36.0f, 120.0f, 680.0f, 96.0f, title)) {
    append_child(panel, l_title);
    g_live.title_handle = pin_handle(l_title);
    g_live.title_obj = g_live.title_handle ? l_title : nullptr;
  }
  if (MonoObject *l_artist = make_label(36.0f, 236.0f, 680.0f, 64.0f, artist)) {
    append_child(panel, l_artist);
    g_live.artist_handle = pin_handle(l_artist);
    g_live.artist_obj = g_live.artist_handle ? l_artist : nullptr;
  }
  if (MonoObject *l_album = make_label(36.0f, 316.0f, 680.0f, 56.0f, album)) {
    append_child(panel, l_album);
    g_live.album_handle = pin_handle(l_album);
    g_live.album_obj = g_live.album_handle ? l_album : nullptr;
  }
  if (MonoObject *l_foot = make_label(
          36.0f, 430.0f, 680.0f, 48.0f,
          "HDMI 48kHz AudioOut (:9081)  •  Auto-updates live on track change")) {
    append_child(panel, l_foot);
  }

  // RIGHT side: Large 1/3-screen square Album Art box (520 x 520)
  std::string art_path = np.cover_path;
  if (art_path.empty() || ::access(art_path.c_str(), R_OK) != 0)
    art_path = kFallbackIconPath;
  if (MonoObject *img_box = new_ui3_object("ImageBox")) {
    call_init_elements(img_box, "ImageBox");
    set_float(img_box, "Widget", "X", 748.0f);
    set_float(img_box, "Widget", "Y", 20.0f);
    set_float(img_box, "Widget", "Width", 520.0f);
    set_float(img_box, "Widget", "Height", 520.0f);
    (void)set_bool(img_box, "Widget", "Visible", true);
    (void)set_int(img_box, "ImageBox", "ImageScaleType", 1); // AspectInside
    (void)load_image_into_box(img_box, art_path);
    append_child(panel, img_box);
    g_live.img_handle = pin_handle(img_box);
    g_live.img_obj = g_live.img_handle ? img_box : nullptr;
  }

  g_live.last_title = title;
  g_live.last_artist = artist;
  g_live.last_album = album;
  g_live.last_art_path = art_path;
  g_live.last_cover_mtime = file_mtime(art_path);

  if (!append_child(item, panel))
    LOG_WARN("[music_focus] failed to append UI3 Music Focus panel");
  else
    LOG_INFO("[music_focus] UI3 Music Player panel attached (title='%s', art='%s')",
             title.c_str(), art_path.c_str());
}

void poll_live_update() {
  if (!g_live.title_obj && !g_live.img_obj)
    return;

  const NowPlayingInfo np = read_now_playing();
  const std::string title =
      np.title.empty() ? "No Track Playing" : np.title;
  const std::string artist =
      np.artist.empty() ? "MaxHEN Remote Music Player" : np.artist;
  const std::string album =
      np.album.empty() ? "Open WebUI Studio (:9080) -> Remote Music" : np.album;

  if (title != g_live.last_title) {
    (void)set_label_text(g_live.title_obj, title);
    g_live.last_title = title;
  }
  if (artist != g_live.last_artist) {
    (void)set_label_text(g_live.artist_obj, artist);
    g_live.last_artist = artist;
  }
  if (album != g_live.last_album) {
    (void)set_label_text(g_live.album_obj, album);
    g_live.last_album = album;
  }

  std::string art_path = np.cover_path;
  if (art_path.empty() || ::access(art_path.c_str(), R_OK) != 0)
    art_path = kFallbackIconPath;
  const int64_t mtime = file_mtime(art_path);
  if (art_path != g_live.last_art_path || mtime != g_live.last_cover_mtime) {
    if (g_live.img_obj)
      (void)load_image_into_box(g_live.img_obj, art_path);
    g_live.last_art_path = art_path;
    g_live.last_cover_mtime = mtime;
  }
}

} // namespace max::shellui::music_focus
