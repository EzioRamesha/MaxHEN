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
#include "shellui_audio.hpp"
#include "shellui_runtime.hpp"

#include <max/log.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

MonoObject *CreateUIColor(float r, float g, float b, float a);

namespace max::shellui::music_focus {
namespace {

constexpr const char *kPuiUi3Namespace = "Sce.PlayStation.PUI.UI3";
constexpr const char *kCustomElementId = "id_music_focus_art";
constexpr const char *kFallbackIconPath = "/user/data/MaxHEN/maxhen.png";

struct LiveMusicPanel {
  bool attached = false;
  MonoObject *title_obj = nullptr;
  MonoObject *artist_obj = nullptr;
  MonoObject *album_obj = nullptr;
  MonoObject *img_obj = nullptr;
  MonoObject *prog_bar = nullptr;
  MonoObject *time_lbl = nullptr;
  MonoObject *spec_bars[max::shellui::audio::kSpectrumBands]{};
  uint32_t title_handle = 0;
  uint32_t artist_handle = 0;
  uint32_t album_handle = 0;
  uint32_t img_handle = 0;
  uint32_t prog_handle = 0;
  uint32_t time_handle = 0;
  uint32_t spec_handles[max::shellui::audio::kSpectrumBands]{};
  std::string last_title;
  std::string last_artist;
  std::string last_album;
  std::string last_art_path;
  std::string last_time_text;
  int64_t last_cover_mtime = 0;
  uint64_t last_vis_seq = 0;
  float last_bar_h[max::shellui::audio::kSpectrumBands]{};
  float last_prog = -1.0f;
  int last_prog_status = -1;
  float ambient_phase = 0.0f;
};

struct Ui3FastMethods {
  MonoImage *bound_pui = nullptr;
  MonoMethod *widget_set_y = nullptr;
  MonoMethod *widget_set_h = nullptr;
  MonoMethod *prog_set_val = nullptr;
  MonoMethod *prog_set_status = nullptr;
  MonoMethod *label_set_text = nullptr;
};

Ui3FastMethods g_fast{};

void ensure_fast_methods() {
  MonoImage *pui = max::shellui::runtime().mono.pui_img;
  if (!pui || !mono_class_from_name || !mono_class_get_property_from_name ||
      !mono_property_get_set_method)
    return;
  if (g_fast.bound_pui == pui)
    return;
  g_fast = {};
  g_fast.bound_pui = pui;
  auto lookup = [&](const char *cls_name, const char *prop_name) -> MonoMethod * {
    MonoClass *cls = mono_class_from_name(pui, kPuiUi3Namespace, cls_name);
    MonoProperty *prop =
        cls ? mono_class_get_property_from_name(cls, prop_name) : nullptr;
    return prop ? mono_property_get_set_method(prop) : nullptr;
  };
  g_fast.widget_set_y = lookup("Widget", "Y");
  g_fast.widget_set_h = lookup("Widget", "Height");
  g_fast.prog_set_val = lookup("ProgressBar", "Progress");
  g_fast.prog_set_status = lookup("ProgressBar", "Status");
  g_fast.label_set_text = lookup("Label", "Text");
}

void invoke_fast(MonoMethod *m, MonoObject *obj, void *arg) {
  if (!m || !obj || !mono_runtime_invoke)
    return;
  void *args[] = {arg};
  MonoObject *exc = nullptr;
  mono_runtime_invoke(m, obj, args, &exc);
}

LiveMusicPanel g_live{};

struct CachedMeta {
  NowPlayingInfo info;
  std::string art_path;
  int64_t art_mtime = 0;
  uint64_t gen = 0;
};

std::mutex g_meta_mu;
CachedMeta g_meta{};
std::atomic<bool> g_meta_poller_started{false};
std::atomic<bool> g_meta_visible{false};

int64_t file_mtime(const std::string &p) {
  if (p.empty())
    return 0;
  struct stat st {};
  return (::stat(p.c_str(), &st) == 0) ? static_cast<int64_t>(st.st_mtime) : 0;
}

void *meta_poller_thread(void *) {
  for (;;) {
    if (g_meta_visible.load(std::memory_order_relaxed)) {
      NowPlayingInfo np = read_now_playing();
      std::string art = np.cover_path;
      if (art.empty() || ::access(art.c_str(), R_OK) != 0)
        art = kFallbackIconPath;
      const int64_t mt = file_mtime(art);
      std::lock_guard<std::mutex> lk(g_meta_mu);
      g_meta.info = std::move(np);
      g_meta.art_path = std::move(art);
      g_meta.art_mtime = mt;
      g_meta.gen += 1;
    }
    ::usleep(g_meta_visible.load(std::memory_order_relaxed) ? 500000 : 1500000);
  }
  return nullptr;
}

void ensure_meta_poller() {
  bool expected = false;
  if (g_meta_poller_started.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    pthread_t th{};
    if (pthread_create(&th, nullptr, meta_poller_thread, nullptr) == 0)
      pthread_detach(th);
  }
}

std::string format_mmss(uint64_t ms) {
  const uint64_t sec = ms / 1000ULL;
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%llu:%02llu",
                static_cast<unsigned long long>(sec / 60ULL),
                static_cast<unsigned long long>(sec % 60ULL));
  return buf;
}

void free_handle(uint32_t &h, MonoObject *&obj) {
  if (h && mono_gchandle_free)
    mono_gchandle_free(h);
  h = 0;
  obj = nullptr;
}

uint32_t pin_handle(MonoObject *obj) {
  return (obj && mono_gchandle_new) ? mono_gchandle_new(obj, /*pinned=*/1) : 0;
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
  g_meta_visible.store(false, std::memory_order_release);
  g_live.attached = false;
  free_handle(g_live.title_handle, g_live.title_obj);
  free_handle(g_live.artist_handle, g_live.artist_obj);
  free_handle(g_live.album_handle, g_live.album_obj);
  free_handle(g_live.img_handle, g_live.img_obj);
  free_handle(g_live.prog_handle, g_live.prog_bar);
  free_handle(g_live.time_handle, g_live.time_lbl);
  for (int i = 0; i < max::shellui::audio::kSpectrumBands; ++i)
    free_handle(g_live.spec_handles[i], g_live.spec_bars[i]);
  g_live.last_title.clear();
  g_live.last_artist.clear();
  g_live.last_album.clear();
  g_live.last_art_path.clear();
  g_live.last_time_text.clear();
  g_live.last_cover_mtime = 0;
  g_live.last_vis_seq = 0;
  for (int i = 0; i < max::shellui::audio::kSpectrumBands; ++i)
    g_live.last_bar_h[i] = 0.0f;
  g_live.last_prog = -1.0f;
  g_live.last_prog_status = -1;
}

void attach_panel(const std::string &element_id, MonoObject *item) {
  if (element_id != kCustomElementId || !item)
    return;

  detach_panel();
  ensure_meta_poller();
  g_meta_visible.store(true, std::memory_order_release);

  MonoObject *panel = new_ui3_object("Panel");
  if (!panel) {
    LOG_WARN("[music_focus] UI3.Panel unavailable");
    return;
  }
  set_float(item, "Widget", "Width", 1300.0f);
  set_float(item, "Widget", "Height", 560.0f);
  set_float(panel, "Widget", "Width", 1300.0f);
  set_float(panel, "Widget", "Height", 560.0f);

  CachedMeta snap{};
  {
    std::lock_guard<std::mutex> lk(g_meta_mu);
    snap = g_meta;
  }
  const NowPlayingInfo &np = snap.info;
  const std::string title =
      np.title.empty() ? "No Track Playing" : np.title;
  const std::string artist =
      np.artist.empty() ? "MaxHEN Remote Music Player" : np.artist;
  const std::string album =
      np.album.empty() ? "Open Web Studio (:9080) -> Remote Music" : np.album;

  // LEFT side: Now Playing metadata (x=36..716)
  if (MonoObject *badge = make_label(
          36.0f, 26.0f, 680.0f, 38.0f,
          "NOW PLAYING   MUSIC FOCUS")) {
    append_child(panel, badge);
  }
  if (MonoObject *l_title = make_label(36.0f, 82.0f, 680.0f, 76.0f, title)) {
    append_child(panel, l_title);
    g_live.title_handle = pin_handle(l_title);
    g_live.title_obj = g_live.title_handle ? l_title : nullptr;
  }
  if (MonoObject *l_artist = make_label(36.0f, 168.0f, 680.0f, 52.0f, artist)) {
    append_child(panel, l_artist);
    g_live.artist_handle = pin_handle(l_artist);
    g_live.artist_obj = g_live.artist_handle ? l_artist : nullptr;
  }
  if (MonoObject *l_album = make_label(36.0f, 224.0f, 680.0f, 44.0f, album)) {
    append_child(panel, l_album);
    g_live.album_handle = pin_handle(l_album);
    g_live.album_obj = g_live.album_handle ? l_album : nullptr;
  }

  // Animated 20-Band Real-Time FFT Spectrum Visualizer (x=36..716, y_base=418)
  constexpr float kSpecBaseY = 418.0f;
  constexpr float kBarW = 24.0f;
  constexpr float kBarGap = 10.0f;
  for (int i = 0; i < max::shellui::audio::kSpectrumBands; ++i) {
    if (MonoObject *bar = new_ui3_object("Panel")) {
      const float bx = 36.0f + static_cast<float>(i) * (kBarW + kBarGap);
      set_float(bar, "Widget", "X", bx);
      set_float(bar, "Widget", "Y", kSpecBaseY - 6.0f);
      set_float(bar, "Widget", "Width", kBarW);
      set_float(bar, "Widget", "Height", 6.0f);
      // Vibrant gradient: Sunset Magenta -> Coral -> Solar Gold across bands
      const float t = static_cast<float>(i) /
                      static_cast<float>(max::shellui::audio::kSpectrumBands - 1);
      const float cr = 0.85f + 0.15f * t;
      const float cg = 0.27f + 0.65f * t;
      const float cb = 0.56f - 0.22f * t;
      if (MonoObject *col = CreateUIColor(cr, cg, cb, 0.95f))
        (void)set_prop(bar, "Panel", "BackgroundColor", col);
      append_child(panel, bar);
      g_live.spec_handles[i] = pin_handle(bar);
      g_live.spec_bars[i] = g_live.spec_handles[i] ? bar : nullptr;
    }
  }

  // Live Playback Progress Bar + mm:ss / mm:ss readout
  if (MonoObject *pbar = new_ui3_object("ProgressBar")) {
    set_float(pbar, "Widget", "X", 36.0f);
    set_float(pbar, "Widget", "Y", 440.0f);
    set_float(pbar, "Widget", "Width", 680.0f);
    set_float(pbar, "Widget", "Height", 10.0f);
    (void)set_int(pbar, "ProgressBar", "Type", 0);
    (void)set_int(pbar, "ProgressBar", "Status", 0);
    if (MonoObject *oc = CreateUIColor(0.24f, 0.28f, 0.36f, 0.85f))
      (void)set_prop(pbar, "ProgressBar", "OuterBarColor", oc);
    if (MonoObject *ic = CreateUIColor(1.00f, 0.84f, 0.36f, 0.98f))
      (void)set_prop(pbar, "ProgressBar", "InnerBarColor", ic);
    set_float(pbar, "ProgressBar", "Progress", 0.0f);
    append_child(panel, pbar);
    g_live.prog_handle = pin_handle(pbar);
    g_live.prog_bar = g_live.prog_handle ? pbar : nullptr;
  }
  if (MonoObject *tlbl = make_label(36.0f, 464.0f, 680.0f, 42.0f,
                                    "0:00 / 0:00   Ready")) {
    append_child(panel, tlbl);
    g_live.time_handle = pin_handle(tlbl);
    g_live.time_lbl = g_live.time_handle ? tlbl : nullptr;
  }

  // RIGHT side: Large square Album Art box (520 x 520)
  std::string art_path =
      snap.art_path.empty() ? std::string(kFallbackIconPath) : snap.art_path;
  if (MonoObject *img_box = new_ui3_object("ImageBox")) {
    call_init_elements(img_box, "ImageBox");
    set_float(img_box, "Widget", "X", 748.0f);
    set_float(img_box, "Widget", "Y", 20.0f);
    set_float(img_box, "Widget", "Width", 520.0f);
    set_float(img_box, "Widget", "Height", 520.0f);
    (void)set_bool(img_box, "Widget", "Visible", true);
    (void)set_int(img_box, "ImageBox", "ImageScaleType", 1);
    (void)load_image_into_box(img_box, art_path);
    append_child(panel, img_box);
    g_live.img_handle = pin_handle(img_box);
    g_live.img_obj = g_live.img_handle ? img_box : nullptr;
  }

  g_live.last_title = title;
  g_live.last_artist = artist;
  g_live.last_album = album;
  g_live.last_art_path = art_path;
  g_live.last_cover_mtime = snap.art_mtime;
  g_live.attached = true;

  if (!append_child(item, panel))
    LOG_WARN("[music_focus] failed to append UI3 Music Focus panel");
  else
    LOG_INFO("[music_focus] UI3 Music Player panel attached (title='%s', art='%s')",
             title.c_str(), art_path.c_str());
}

void tick_spectrum_frame() {
  if (!g_live.attached)
    return;

  ensure_fast_methods();

  const auto vis = max::shellui::audio::get_vis_snapshot();
  if (vis.seq == g_live.last_vis_seq && !vis.playing)
    return;
  g_live.last_vis_seq = vis.seq;

  // Detect if playing with silent bands (fallback to gentle ambient wave)
  float max_band = 0.0f;
  if (vis.playing && !vis.paused) {
    for (int i = 0; i < max::shellui::audio::kSpectrumBands; ++i)
      max_band = std::max(max_band, vis.bands[i]);
  }
  const bool use_ambient = (vis.playing && !vis.paused && max_band < 0.008f);
  if (use_ambient)
    g_live.ambient_phase += 0.09f;

  constexpr float kSpecBaseY = 418.0f;
  constexpr float kMinH = 6.0f;
  constexpr float kMaxH = 112.0f;
  for (int i = 0; i < max::shellui::audio::kSpectrumBands; ++i) {
    if (!g_live.spec_bars[i])
      continue;
    float lvl = 0.0f;
    if (use_ambient) {
      const float s = std::sin(g_live.ambient_phase + static_cast<float>(i) * 0.42f);
      lvl = 0.08f + 0.14f * (0.5f + 0.5f * s);
    } else if (vis.playing && !vis.paused) {
      lvl = std::clamp(vis.bands[i], 0.0f, 1.0f);
    }
    float h = kMinH + lvl * (kMaxH - kMinH);
    if (std::fabs(h - g_live.last_bar_h[i]) >= 0.75f) {
      float y = kSpecBaseY - h;
      invoke_fast(g_fast.widget_set_y, g_live.spec_bars[i], &y);
      invoke_fast(g_fast.widget_set_h, g_live.spec_bars[i], &h);
      g_live.last_bar_h[i] = h;
    }
  }

  if (g_live.prog_bar) {
    float prog = 0.0f;
    if (vis.duration_ms > 0) {
      prog = std::clamp(static_cast<float>(vis.elapsed_ms) /
                            static_cast<float>(vis.duration_ms),
                        0.0f, 1.0f);
    }
    if (std::fabs(prog - g_live.last_prog) >= 0.001f) {
      invoke_fast(g_fast.prog_set_val, g_live.prog_bar, &prog);
      g_live.last_prog = prog;
    }
    int status = vis.paused ? 1 : 0;
    if (status != g_live.last_prog_status) {
      invoke_fast(g_fast.prog_set_status, g_live.prog_bar, &status);
      g_live.last_prog_status = status;
    }
  }

  if (g_live.time_lbl) {
    const char *state =
        !vis.playing ? "Idle" : (vis.paused ? "Paused" : "Playing");
    char tbuf[96];
    std::snprintf(tbuf, sizeof(tbuf), "%s / %s   %s   Vol %d%%",
                  format_mmss(vis.elapsed_ms).c_str(),
                  format_mmss(vis.duration_ms).c_str(), state, vis.volume);
    if (g_live.last_time_text != tbuf) {
      MonoDomain *dom = current_domain();
      MonoString *s = (dom && mono_string_new) ? mono_string_new(dom, tbuf) : nullptr;
      if (s && g_fast.label_set_text)
        invoke_fast(g_fast.label_set_text, g_live.time_lbl, s);
      else
        (void)set_label_text(g_live.time_lbl, tbuf);
      g_live.last_time_text = tbuf;
    }
  }
}

void poll_live_update() {
  if (!g_live.attached || (!g_live.title_obj && !g_live.img_obj))
    return;

  CachedMeta snap{};
  {
    std::lock_guard<std::mutex> lk(g_meta_mu);
    snap = g_meta;
  }
  const NowPlayingInfo &np = snap.info;
  const std::string title =
      np.title.empty() ? "No Track Playing" : np.title;
  const std::string artist =
      np.artist.empty() ? "MaxHEN Remote Music Player" : np.artist;
  const std::string album =
      np.album.empty() ? "Open Web Studio (:9080) -> Remote Music" : np.album;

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

  const std::string art_path =
      snap.art_path.empty() ? std::string(kFallbackIconPath) : snap.art_path;
  if (art_path != g_live.last_art_path ||
      snap.art_mtime != g_live.last_cover_mtime) {
    if (g_live.img_obj)
      (void)load_image_into_box(g_live.img_obj, art_path);
    g_live.last_art_path = art_path;
    g_live.last_cover_mtime = snap.art_mtime;
  }
}

} // namespace max::shellui::music_focus
