/* Copyright (C) 2025 MaxHEN / LightningMods — OnPress overlay domain */
#include "onpress.hpp"
#include "overlay_runtime.hpp"
#include "shellui_audio.hpp"
#include <arpa/inet.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <netinet/in.h>
#include <pthread.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

/** Tear down all segments, recompute horizontal packing, rebuild enabled ones. */
void rebuild_overlay_bar() {
  RemoveGameWidget(REMOVE_ALL_OVERLAYS);
  apply_overlay_layout();
  const ShelluiOverlaySnapshot snap = shellui_overlay_snapshot();
  bool ok = true;
  if (snap.settings.overlay_enabled) {
    ok = max::shellui::shellui_create_enabled_overlay_widgets(snap);
  }
  if (ok) {
    max::shellui::shellui_overlay_notify_rebuilt(shellui_overlay_snapshot());
  }
}

static OnPressResult toggle_overlay_flag(OnPressContext &ctx, bool &flag) {
  if (atoi(ctx.value.c_str()) == flag) {
    return OnPressResult::EarlyReturn;
  }
  flag = !flag;
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_enabled(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_enabled);
}

static OnPressResult id_overlay_background(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_background);
}

static OnPressResult id_overlay_gpu(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_gpu);
}

static OnPressResult id_overlay_cpu(OnPressContext &ctx) {
  if (atoi(ctx.value.c_str()) == ctx.pending.overlay_cpu) {
    return OnPressResult::EarlyReturn;
  }
  if (!atoi(ctx.value.c_str()) && ctx.pending.all_cpu_usage) {
    notify("notify.overlay.disable_cpu_first");
    return OnPressResult::EarlyReturn;
  }
  ctx.pending.overlay_cpu = !ctx.pending.overlay_cpu;
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_fps(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_fps);
}

static OnPressResult id_overlay_ram(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_ram);
}

static OnPressResult id_overlay_ip(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_ip);
}

static OnPressResult id_overlay_fan(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_fan);
}

static OnPressResult id_overlay_time(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_time);
}

static OnPressResult id_all_cpu_usage(OnPressContext &ctx) {
  if (ctx.pending.all_cpu_usage == atoi(ctx.value.c_str())) {
    return OnPressResult::EarlyReturn;
  }
  if (!ctx.pending.overlay_cpu) {
    notify("notify.overlay.enable_cpu_first");
    return OnPressResult::EarlyReturn;
  }
  ctx.pending.all_cpu_usage = !ctx.pending.all_cpu_usage;
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_change_pos(OnPressContext &ctx) {
  if ((overlay_positions)atoi(ctx.value.c_str()) == ctx.pending.overlay_pos) {
    return OnPressResult::EarlyReturn;
  }
  ctx.pending.overlay_pos = atoi(ctx.value.c_str());
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_align(OnPressContext &ctx) {
  const int align = atoi(ctx.value.c_str());
  if (align == ctx.pending.overlay_align) {
    return OnPressResult::EarlyReturn;
  }
  ctx.pending.overlay_align = align;
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_offset_x(OnPressContext &ctx) {
  const int off = atoi(ctx.value.c_str());
  if (off == ctx.pending.overlay_offset_x) {
    return OnPressResult::EarlyReturn;
  }
  ctx.pending.overlay_offset_x = off;
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_offset_y(OnPressContext &ctx) {
  const int off = atoi(ctx.value.c_str());
  if (off == ctx.pending.overlay_offset_y) {
    return OnPressResult::EarlyReturn;
  }
  ctx.pending.overlay_offset_y = off;
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_font_size(OnPressContext &ctx) {
  const int size = atoi(ctx.value.c_str());
  if (size == ctx.pending.overlay_font_size) {
    return OnPressResult::EarlyReturn;
  }
  if (size != max::kOverlayFontSmall && size != max::kOverlayFontMedium &&
      size != max::kOverlayFontLarge) {
    return OnPressResult::EarlyReturn;
  }
  ctx.pending.overlay_font_size = size;
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult overlay_set_order(OnPressContext &ctx, int metric) {
  const int position = atoi(ctx.value.c_str());
  const int current =
      max::overlay_metric_position(ctx.pending.overlay_order, metric);
  if (position == current) {
    return OnPressResult::EarlyReturn;
  }
  if (position < 1 || position > max::kOverlayMetricCount) {
    return OnPressResult::EarlyReturn;
  }
  max::overlay_move_metric(ctx.pending.overlay_order, metric, position);
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_fps_order(OnPressContext &ctx) {
  return overlay_set_order(ctx, max::kOverlayMetricFps);
}

static OnPressResult id_overlay_cpu_order(OnPressContext &ctx) {
  return overlay_set_order(ctx, max::kOverlayMetricCpu);
}

static OnPressResult id_overlay_gpu_order(OnPressContext &ctx) {
  return overlay_set_order(ctx, max::kOverlayMetricGpu);
}

static OnPressResult id_overlay_ram_order(OnPressContext &ctx) {
  return overlay_set_order(ctx, max::kOverlayMetricMemory);
}

static OnPressResult id_overlay_ip_order(OnPressContext &ctx) {
  return overlay_set_order(ctx, max::kOverlayMetricIp);
}

static OnPressResult id_overlay_fan_order(OnPressContext &ctx) {
  return overlay_set_order(ctx, max::kOverlayMetricFan);
}

static OnPressResult id_overlay_time_order(OnPressContext &ctx) {
  return overlay_set_order(ctx, max::kOverlayMetricTime);
}

static OnPressResult id_overlay_fahrenheit(OnPressContext &ctx) {
  return toggle_overlay_flag(ctx, ctx.pending.overlay_fahrenheit);
}

static OnPressResult id_overlay_label_color(OnPressContext &ctx) {
  static constexpr uint8_t kPal[][3] = {
      {255, 0, 255},   // 0: Magenta (nexHEN)
      {0, 220, 255},   // 1: Cyan
      {60, 230, 100},  // 2: Green
      {255, 220, 40},  // 3: Yellow
      {255, 60, 60},   // 4: Red
      {255, 145, 0},   // 5: Orange
      {70, 140, 255},  // 6: Blue
      {255, 255, 255}, // 7: White
  };
  const int idx = atoi(ctx.value.c_str());
  if (idx < 0 || idx >= static_cast<int>(sizeof(kPal) / sizeof(kPal[0])))
    return OnPressResult::EarlyReturn;
  ctx.pending.overlay_label_r = kPal[idx][0];
  ctx.pending.overlay_label_g = kPal[idx][1];
  ctx.pending.overlay_label_b = kPal[idx][2];
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_value_color(OnPressContext &ctx) {
  static constexpr uint8_t kPal[][3] = {
      {255, 255, 255}, // 0: White
      {0, 220, 255},   // 1: Cyan
      {60, 230, 100},  // 2: Green
      {255, 220, 40},  // 3: Yellow
      {255, 0, 255},   // 4: Magenta
      {255, 145, 0},   // 5: Orange
  };
  const int idx = atoi(ctx.value.c_str());
  if (idx < 0 || idx >= static_cast<int>(sizeof(kPal) / sizeof(kPal[0])))
    return OnPressResult::EarlyReturn;
  ctx.pending.overlay_value_r = kPal[idx][0];
  ctx.pending.overlay_value_g = kPal[idx][1];
  ctx.pending.overlay_value_b = kPal[idx][2];
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_bg_color(OnPressContext &ctx) {
  static constexpr uint8_t kPal[][3] = {
      {0, 0, 0},    // 0: Black
      {8, 20, 48},  // 1: Dark Blue
      {32, 12, 48}, // 2: Dark Purple
      {36, 36, 40}, // 3: Dark Gray
  };
  const int idx = atoi(ctx.value.c_str());
  if (idx < 0 || idx >= static_cast<int>(sizeof(kPal) / sizeof(kPal[0])))
    return OnPressResult::EarlyReturn;
  ctx.pending.overlay_bg_r = kPal[idx][0];
  ctx.pending.overlay_bg_g = kPal[idx][1];
  ctx.pending.overlay_bg_b = kPal[idx][2];
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult id_overlay_bg_alpha(OnPressContext &ctx) {
  const int a = atoi(ctx.value.c_str());
  if (a < 0 || a > 255 || a == static_cast<int>(ctx.pending.overlay_bg_a))
    return OnPressResult::EarlyReturn;
  ctx.pending.overlay_bg_a = static_cast<uint8_t>(a);
  ctx.rebuild_overlay = true;
  return OnPressResult::Handled;
}

static OnPressResult toggle_service_flag(OnPressContext &ctx, bool &flag) {
  const bool next = atoi(ctx.value.c_str()) != 0;
  if (next == flag)
    return OnPressResult::EarlyReturn;
  flag = next;
  return OnPressResult::Handled;
}

static OnPressResult id_svc_ftpsrv(OnPressContext &ctx) {
  return toggle_service_flag(ctx, ctx.pending.svc_ftpsrv);
}
static OnPressResult id_svc_klogsrv(OnPressContext &ctx) {
  return toggle_service_flag(ctx, ctx.pending.klog_server_enabled);
}
static OnPressResult id_svc_binsrv(OnPressContext &ctx) {
  return toggle_service_flag(ctx, ctx.pending.svc_binsrv);
}
static OnPressResult id_svc_shsrv(OnPressContext &ctx) {
  return toggle_service_flag(ctx, ctx.pending.svc_shsrv);
}
static OnPressResult id_svc_gdbsrv(OnPressContext &ctx) {
  return toggle_service_flag(ctx, ctx.pending.svc_gdbsrv);
}
static OnPressResult id_svc_rpcsrv(OnPressContext &ctx) {
  return toggle_service_flag(ctx, ctx.pending.svc_rpcsrv);
}
static std::mutex g_audio_ctrl_mu;
static std::condition_variable g_audio_ctrl_cv;
static std::deque<std::string> g_audio_ctrl_q;
static std::atomic<bool> g_audio_ctrl_started{false};

static void *audio_control_worker(void *) {
  for (;;) {
    std::string body;
    {
      std::unique_lock<std::mutex> lk(g_audio_ctrl_mu);
      g_audio_ctrl_cv.wait(lk, [] { return !g_audio_ctrl_q.empty(); });
      body = std::move(g_audio_ctrl_q.front());
      g_audio_ctrl_q.pop_front();
    }
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
      continue;
    struct timeval tv {
      0, 500000
    };
    (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9080);
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) ==
        0) {
      char hdr[256];
      const int n = std::snprintf(hdr, sizeof(hdr),
                                  "POST /api/audio/control HTTP/1.1\r\n"
                                  "Host: 127.0.0.1:9080\r\n"
                                  "Content-Type: application/json\r\n"
                                  "Content-Length: %zu\r\n"
                                  "Connection: close\r\n\r\n",
                                  body.size());
      if (n > 0) {
        (void)::send(s, hdr, static_cast<size_t>(n), 0);
        (void)::send(s, body.data(), body.size(), 0);
        char resp[128];
        (void)::recv(s, resp, sizeof(resp), 0);
      }
    }
    ::close(s);
  }
  return nullptr;
}

static void enqueue_audio_control(const std::string &json_body) {
  bool expected = false;
  if (g_audio_ctrl_started.compare_exchange_strong(expected, true,
                                                   std::memory_order_acq_rel)) {
    pthread_t th{};
    if (pthread_create(&th, nullptr, audio_control_worker, nullptr) == 0)
      pthread_detach(th);
    else
      g_audio_ctrl_started.store(false, std::memory_order_release);
  }
  {
    std::lock_guard<std::mutex> lk(g_audio_ctrl_mu);
    if (g_audio_ctrl_q.size() >= 16)
      g_audio_ctrl_q.pop_front();
    g_audio_ctrl_q.push_back(json_body);
  }
  g_audio_ctrl_cv.notify_one();
}

static OnPressResult id_music_focus_bgm_mute(OnPressContext &ctx) {
  const bool next = atoi(ctx.value.c_str()) != 0;
  max::shellui::audio::set_bgm_mute_locked(next);
  return OnPressResult::EarlyReturn;
}
static OnPressResult id_music_focus_play_pause(OnPressContext &) {
  enqueue_audio_control("{\"cmd\":\"toggle_pause\"}");
  return OnPressResult::EarlyReturn;
}
static OnPressResult id_music_focus_next(OnPressContext &) {
  enqueue_audio_control("{\"cmd\":\"next\"}");
  return OnPressResult::EarlyReturn;
}
static OnPressResult id_music_focus_prev(OnPressContext &) {
  enqueue_audio_control("{\"cmd\":\"prev\"}");
  return OnPressResult::EarlyReturn;
}
static OnPressResult id_music_focus_volume(OnPressContext &ctx) {
  const int v = atoi(ctx.value.c_str());
  const int clamped = v < 0 ? 0 : (v > 100 ? 100 : v);
  enqueue_audio_control("{\"cmd\":\"volume\",\"volume\":" +
                        std::to_string(clamped) + "}");
  return OnPressResult::EarlyReturn;
}

static const OnPressExactEntry kExact[] = {
    {"id_overlay_enabled", id_overlay_enabled},
    {"id_overlay_background", id_overlay_background},
    {"id_overlay_gpu", id_overlay_gpu},
    {"id_overlay_cpu", id_overlay_cpu},
    {"id_overlay_fps", id_overlay_fps},
    {"id_overlay_ram", id_overlay_ram},
    {"id_overlay_ip", id_overlay_ip},
    {"id_overlay_fan", id_overlay_fan},
    {"id_overlay_time", id_overlay_time},
    {"id_all_cpu_usage", id_all_cpu_usage},
    {"id_overlay_change_pos", id_overlay_change_pos},
    {"id_overlay_align", id_overlay_align},
    {"id_overlay_offset_x", id_overlay_offset_x},
    {"id_overlay_offset_y", id_overlay_offset_y},
    {"id_overlay_font_size", id_overlay_font_size},
    {"id_overlay_fps_order", id_overlay_fps_order},
    {"id_overlay_cpu_order", id_overlay_cpu_order},
    {"id_overlay_gpu_order", id_overlay_gpu_order},
    {"id_overlay_ram_order", id_overlay_ram_order},
    {"id_overlay_ip_order", id_overlay_ip_order},
    {"id_overlay_fan_order", id_overlay_fan_order},
    {"id_overlay_time_order", id_overlay_time_order},
    {"id_overlay_fahrenheit", id_overlay_fahrenheit},
    {"id_overlay_label_color", id_overlay_label_color},
    {"id_overlay_value_color", id_overlay_value_color},
    {"id_overlay_bg_color", id_overlay_bg_color},
    {"id_overlay_bg_alpha", id_overlay_bg_alpha},
    {"id_svc_ftpsrv", id_svc_ftpsrv},
    {"id_svc_klogsrv", id_svc_klogsrv},
    {"id_svc_binsrv", id_svc_binsrv},
    {"id_svc_shsrv", id_svc_shsrv},
    {"id_svc_gdbsrv", id_svc_gdbsrv},
    {"id_svc_rpcsrv", id_svc_rpcsrv},
    {"id_music_focus_bgm_mute", id_music_focus_bgm_mute},
    {"id_music_focus_play_pause", id_music_focus_play_pause},
    {"id_music_focus_next", id_music_focus_next},
    {"id_music_focus_prev", id_music_focus_prev},
    {"id_music_focus_volume", id_music_focus_volume},
};

const OnPressExactEntry *onpress_overlay_exact(size_t *count) {
  *count = sizeof(kExact) / sizeof(kExact[0]);
  return kExact;
}
