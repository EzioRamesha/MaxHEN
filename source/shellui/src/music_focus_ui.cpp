/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Music Focus Mode UI2 Music Player Hero Card:
 * Displays track title, artist, album, and audio status on the LEFT,
 * and crisp album art (or MaxHEN rounded emblem fallback) on the RIGHT
 * inside the Legacy Settings <user_custom id="id_music_focus_art"> slot.
 */

#include "music_focus_ui.hpp"

#include "external_symbols.hpp"
#include "hooked_funcs.hpp"
#include "shellui_runtime.hpp"

#include <max/log.h>

#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace max::shellui::music_focus {
namespace {

constexpr const char *kPuiUi2Namespace = "Sce.PlayStation.PUI.UI2";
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

MonoObject *new_ui2_object(const char *class_name) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  MonoDomain *domain = current_domain();
  if (!pui || !domain || !class_name || !mono_class_from_name ||
      !mono_object_new || !mono_runtime_object_init) {
    return nullptr;
  }
  MonoClass *klass = mono_class_from_name(pui, kPuiUi2Namespace, class_name);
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
  MonoClass *klass = mono_class_from_name(pui, kPuiUi2Namespace, class_name);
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

bool set_bool(MonoObject *obj, const char *class_name, const char *prop_name,
              bool val) {
  return set_prop(obj, class_name, prop_name, &val);
}

bool append_child(MonoObject *parent, MonoObject *child) {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !parent || !child || !mono_class_from_name ||
      !mono_method_desc_new || !mono_method_desc_search_in_class ||
      !mono_method_desc_free || !mono_runtime_invoke) {
    return false;
  }
  MonoClass *widget_class =
      mono_class_from_name(pui, kPuiUi2Namespace, "Widget");
  MonoMethodDesc *desc = mono_method_desc_new(
      ":AppendChild(Sce.PlayStation.PUI.UI2.Widget)", 1);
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
      mono_class_from_name(pui, kPuiUi2Namespace, "ImageAsset");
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
    LOG_WARN("[music_focus] UI2.ImageAsset(%s) threw", path.c_str());
    return nullptr;
  }
  return asset;
}

MonoObject *make_label(float x, float y, float w, float h,
                       const std::string &text, int font_pt, float r, float g,
                       float b, float a) {
  MonoDomain *domain = current_domain();
  MonoObject *lbl = new_ui2_object("Label");
  if (!lbl || !domain || !mono_string_new)
    return nullptr;
  set_float(lbl, "Widget", "X", x);
  set_float(lbl, "Widget", "Y", y);
  set_float(lbl, "Widget", "Width", w);
  set_float(lbl, "Widget", "Height", h);
  if (MonoObject *font = CreateUIFont(font_pt, 0, 0))
    set_prop(lbl, "Label", "Font", font);
  if (MonoObject *col = CreateUIColor(r, g, b, a))
    set_prop(lbl, "Label", "TextColor", col);
  if (MonoString *s = mono_string_new(domain, text.c_str()))
    set_prop(lbl, "Label", "Text", s);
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

  MonoObject *panel = new_ui2_object("Panel");
  if (!panel) {
    LOG_WARN("[music_focus] UI2.Panel unavailable");
    return;
  }
  set_float(panel, "Widget", "Width", 1140.0f);
  set_float(panel, "Widget", "Height", 360.0f);
  if (MonoObject *bg = CreateUIColor(0.05f, 0.08f, 0.14f, 0.85f)) {
    set_prop(panel, "Panel", "BackgroundColor", bg);
    set_bool(panel, "Panel", "BackgroundVisibility", true);
  }

  const NowPlayingInfo np = read_now_playing();
  const std::string title =
      np.title.empty() ? "No Track Playing" : np.title;
  const std::string artist =
      np.artist.empty() ? "MaxHEN Remote Music Player" : np.artist;
  const std::string album =
      np.album.empty() ? "Open WebUI Studio (:9080) -> Remote Music" : np.album;

  // LEFT side: Now Playing Music Player metadata
  if (MonoObject *badge = make_label(
          36.0f, 28.0f, 700.0f, 36.0f,
          "NOW PLAYING  •  MUSIC FOCUS (8-CH BGM MUTED)", 20, 0.22f, 0.74f,
          0.97f, 1.0f)) {
    append_child(panel, badge);
  }
  if (MonoObject *l_title = make_label(36.0f, 82.0f, 710.0f, 64.0f, title, 34,
                                       1.0f, 1.0f, 1.0f, 1.0f)) {
    append_child(panel, l_title);
    g_live.title_handle = pin_handle(l_title);
    g_live.title_obj = g_live.title_handle ? l_title : nullptr;
  }
  if (MonoObject *l_artist = make_label(36.0f, 158.0f, 710.0f, 46.0f, artist,
                                        24, 0.86f, 0.78f, 1.0f, 1.0f)) {
    append_child(panel, l_artist);
    g_live.artist_handle = pin_handle(l_artist);
    g_live.artist_obj = g_live.artist_handle ? l_artist : nullptr;
  }
  if (MonoObject *l_album = make_label(36.0f, 212.0f, 710.0f, 42.0f, album, 20,
                                       0.72f, 0.78f, 0.86f, 1.0f)) {
    append_child(panel, l_album);
    g_live.album_handle = pin_handle(l_album);
    g_live.album_obj = g_live.album_handle ? l_album : nullptr;
  }
  if (MonoObject *l_foot = make_label(
          36.0f, 288.0f, 710.0f, 36.0f,
          "HDMI 48kHz AudioOut (:9081)  •  Auto-updates live on track change",
          18, 0.56f, 0.68f, 0.80f, 1.0f)) {
    append_child(panel, l_foot);
  }

  // RIGHT side: Large square Album Art box (312 x 312)
  std::string art_path = np.cover_path;
  if (art_path.empty() || ::access(art_path.c_str(), R_OK) != 0)
    art_path = kFallbackIconPath;
  if (MonoObject *img_box = new_ui2_object("ImageBox")) {
    set_float(img_box, "Widget", "X", 792.0f);
    set_float(img_box, "Widget", "Y", 24.0f);
    set_float(img_box, "Widget", "Width", 312.0f);
    set_float(img_box, "Widget", "Height", 312.0f);
    if (MonoObject *asset = load_image_asset(art_path)) {
      if (!set_prop(img_box, "ImageBox", "Image", asset))
        LOG_WARN("[music_focus] UI2.ImageBox.Image setter failed");
      else
        LOG_INFO("[music_focus] attached album art: %s", art_path.c_str());
    }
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
    LOG_WARN("[music_focus] failed to append UI2 Music Focus panel");
}

void poll_live_update() {
  if (!g_live.title_obj && !g_live.img_obj)
    return;
  MonoDomain *domain = current_domain();
  if (!domain || !mono_string_new)
    return;

  const NowPlayingInfo np = read_now_playing();
  const std::string title =
      np.title.empty() ? "No Track Playing" : np.title;
  const std::string artist =
      np.artist.empty() ? "MaxHEN Remote Music Player" : np.artist;
  const std::string album =
      np.album.empty() ? "Open WebUI Studio (:9080) -> Remote Music" : np.album;

  if (title != g_live.last_title) {
    if (g_live.title_obj) {
      if (MonoString *s = mono_string_new(domain, title.c_str()))
        set_prop(g_live.title_obj, "Label", "Text", s);
    }
    g_live.last_title = title;
  }
  if (artist != g_live.last_artist) {
    if (g_live.artist_obj) {
      if (MonoString *s = mono_string_new(domain, artist.c_str()))
        set_prop(g_live.artist_obj, "Label", "Text", s);
    }
    g_live.last_artist = artist;
  }
  if (album != g_live.last_album) {
    if (g_live.album_obj) {
      if (MonoString *s = mono_string_new(domain, album.c_str()))
        set_prop(g_live.album_obj, "Label", "Text", s);
    }
    g_live.last_album = album;
  }

  std::string art_path = np.cover_path;
  if (art_path.empty() || ::access(art_path.c_str(), R_OK) != 0)
    art_path = kFallbackIconPath;
  const int64_t mtime = file_mtime(art_path);
  if (art_path != g_live.last_art_path || mtime != g_live.last_cover_mtime) {
    if (g_live.img_obj) {
      if (MonoObject *asset = load_image_asset(art_path))
        (void)set_prop(g_live.img_obj, "ImageBox", "Image", asset);
    }
    g_live.last_art_path = art_path;
    g_live.last_cover_mtime = mtime;
  }
}

} // namespace max::shellui::music_focus
