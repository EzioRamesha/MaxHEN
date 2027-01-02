/* Copyright (C) 2025 MaxHEN / LightningMods — P0 split. */

#include "external_symbols.hpp"
#include "folders.hpp"
#include "hooked_funcs.hpp"
#include "ipc.hpp"
#include "music_focus_ui.hpp"
#include "quick_drawer_ui.hpp"
#include "toolbox_hero_ui.hpp"
#include "overlay_cpu_usage.hpp"
#include "overlay_runtime.hpp"
#include "overlay_telemetry.hpp"
#include "overlay_text_metrics.hpp"
#include "pkg_installer.hpp"
#include "plugin_progress.hpp"
#include "shellui_runtime.hpp"
#include "shellui_state.hpp"
#include "startup_guard.hpp"

#include <max/fps_dce.hpp>
#include <max/fps_sample.h>
#include <max/freeze_hb.h>
#include <max/net.h>
#include <max/settings.hpp>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

namespace {
std::atomic<bool> g_vr_active_flag{false};
std::atomic<bool> g_vr_poller_stop{false};
std::atomic<bool> g_vr_poller_paused{false};
std::mutex g_vr_poller_mutex;
bool g_vr_poller_started = false;
pthread_t g_vr_poller_thread{};

void *vr_active_poller_thread(void *) {
  while (!g_vr_poller_stop.load(std::memory_order_acquire)) {
    if (!g_vr_poller_paused.load(std::memory_order_acquire)) {
      bool next_vr = false;
      const int vfd = ::open("/user/data/MaxHEN/tmp/vr_active", O_RDONLY);
      if (vfd >= 0) {
        char ch = '0';
        if (::read(vfd, &ch, 1) == 1 && ch == '1')
          next_vr = true;
        ::close(vfd);
      }
      g_vr_active_flag.store(next_vr, std::memory_order_relaxed);
    }
    for (int i = 0; i < 10 && !g_vr_poller_stop.load(std::memory_order_acquire);
         ++i) {
      ::usleep(100000);
    }
  }
  return nullptr;
}

void ensure_vr_poller_started() {
  std::lock_guard<std::mutex> lock(g_vr_poller_mutex);
  if (g_vr_poller_started)
    return;
  g_vr_poller_stop.store(false, std::memory_order_release);
  if (pthread_create(&g_vr_poller_thread, nullptr, vr_active_poller_thread,
                     nullptr) == 0) {
    g_vr_poller_started = true;
  }
}

void stop_vr_poller() {
  pthread_t th{};
  bool should_join = false;
  {
    std::lock_guard<std::mutex> lock(g_vr_poller_mutex);
    if (g_vr_poller_started) {
      g_vr_poller_stop.store(true, std::memory_order_release);
      th = g_vr_poller_thread;
      g_vr_poller_started = false;
      should_join = true;
    }
  }
  if (should_join) {
    pthread_join(th, nullptr);
  }
}
} // namespace

using OrbisKernelTimespec = max::overlay::KernelTimespec;
using ProcStats = max::overlay::ProcStats;
using max::overlay::calc_cpu_usage;
using max::overlay::kCpuCores;
using max::overlay::kMaxProcThreads;
using max::overlay::ThreadUsageBank;

extern "C" {
#if !defined(PS4) && !defined(MAX_HOST_TEST)
#include <ps5/kernel.h>
#endif
int sceKernelGetSocSensorTemperature(int sensorId, int *soctime);
int get_page_table_stats(int vm, int type, int *total, int *free);
int sceKernelGetCpuUsage(ProcStats *out, int32_t *size);
int sceKernelGetThreadName(uint32_t id, char *out);
int sceKernelGetCpuTemperature(int *cputemp);
int sceKernelClockGettime(int clockId, OrbisKernelTimespec *tp);
int sceLncUtilKillAppWithReason(int appId, int reason);
int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                             uint32_t flags, const void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);
}

int KillAppWithReason_Hook(int appId, int reason) {
  return sceLncUtilKillAppWithReason(appId, reason);
}

namespace {

constexpr int kOverlayInitDelayFrames = 30;
constexpr int kOverlayUpdateIntervalFrames = 60;
constexpr int kFpsUpdateIntervalFrames = 2;

constexpr int kClockIdRealtime = 4;
constexpr int kVmSystem = 1;
constexpr int kPageTableRam = 1;
constexpr int kPageTableVram = 2;

struct PageTableMemory {
  int used = 0;
  int free = 0;
  int total = 0;
};

/**
 * Heap-allocated on demand only while CPU usage monitoring is active; freed as
 * soon as CPU monitoring is disabled or ShellUI tears down (eliminates ~360 KB
 * of permanent static .bss inside SceShellUI).
 */
struct CpuUsageSampler {
  unsigned int idle_tid[kCpuCores] = {};
  bool idle_discovered = false;
  int current_bank = 0;
  ThreadUsageBank banks[2]{};
};

struct OverlaySessionState {
  bool inited = false;
  int frames_until_init = kOverlayInitDelayFrames;
  int frames_until_update = 0;
  int frames_until_fps = 0;
  uint64_t last_gen = 0;
  max::Settings last_cfg{};
  uint64_t built_gen = 0;
  max::Settings built_cfg{};
  bool has_built_cfg = false;

  char gpu_temp[32] = {};
  char gpu_usage[48] = {};
  char cpu_temp[32] = {};
  char cpu_usage[120] = {};
  char ram_str[48] = {};
  char ip_address[64] = {};
  char fan_str[48] = "--%";
  char fps_str[16] = "--";
  char time_str[24] = "--:--:--";
  bool vr_hidden = false;
  int frames_until_vr_check = 0;

  std::unique_ptr<CpuUsageSampler> cpu_sampler;
};

OverlaySessionState g_overlay{};

bool read_page_table_stats(int vm, int type, PageTableMemory *out) {
  int total = 0;
  int free_mem = 0;
  if (get_page_table_stats(vm, type, &total, &free_mem) != -1 && total > 0) {
    if (out) {
      out->total = total;
      out->free = free_mem;
      out->used = (total > free_mem) ? (total - free_mem) : 0;
    }
    return true;
  }
  if (type == kPageTableRam) {
    uint64_t page_size = 4096;
    uint64_t page_count = 0;
    uint64_t free_count = 0;
    size_t len = sizeof(page_size);
    (void)::sysctlbyname("hw.pagesize", &page_size, &len, nullptr, 0);
    len = sizeof(page_count);
    const int rc1 = ::sysctlbyname("vm.stats.vm.v_page_count", &page_count, &len, nullptr, 0);
    len = sizeof(free_count);
    const int rc2 = ::sysctlbyname("vm.stats.vm.v_free_count", &free_count, &len, nullptr, 0);
    if (rc1 == 0 && rc2 == 0 && page_count > 0) {
      const int tot_mb = static_cast<int>((page_count * page_size) / (1024ULL * 1024ULL));
      const int free_mb = static_cast<int>((free_count * page_size) / (1024ULL * 1024ULL));
      if (out) {
        out->total = tot_mb;
        out->free = free_mb;
        out->used = (tot_mb > free_mb) ? (tot_mb - free_mb) : 0;
      }
      return true;
    }
  }
  return false;
}

void discover_idle_thread_ids(CpuUsageSampler &sampler) {
  int32_t count = kMaxProcThreads;
  ProcStats *scratch = sampler.banks[0].threads;
  if (sceKernelGetCpuUsage(scratch, &count) || count <= 0)
    return;

  char thread_name[0x40];
  int core = 0;
  const int limit = count < kMaxProcThreads ? count : kMaxProcThreads;
  for (int i = 0; i < limit; ++i) {
    if (!sceKernelGetThreadName(scratch[i].td_tid, thread_name) &&
        std::sscanf(thread_name, "SceIdleCpu%d", &core) == 1 && core >= 0 &&
        core < kCpuCores) {
      sampler.idle_tid[core] = scratch[i].td_tid;
    }
  }
  sampler.idle_discovered = true;
}

CpuUsageSampler *ensure_cpu_sampler(const max::Settings &cfg) {
  const bool need_cpu =
      cfg.overlay_enabled && (cfg.overlay_cpu || cfg.all_cpu_usage);
  if (!need_cpu) {
    g_overlay.cpu_sampler.reset();
    return nullptr;
  }
  if (!g_overlay.cpu_sampler)
    g_overlay.cpu_sampler = std::make_unique<CpuUsageSampler>();
  if (!g_overlay.cpu_sampler->idle_discovered)
    discover_idle_thread_ids(*g_overlay.cpu_sampler);
  return g_overlay.cpu_sampler.get();
}

bool init_overlay_once() {
  auto &rt = max::shellui::runtime();
  if (!rt.mono.pui_img || !rt.game_scene())
    return false;

  MonoObject *root = Get_Property<MonoObject *>(
      rt.mono.pui_img, "Sce.PlayStation.PUI.UI2", "Scene", rt.game_scene(),
      "RootWidget");
  if (!root)
    return false;

  float screen_w = 0.0f;
  float screen_h = 0.0f;
  if (!resolve_root_dimensions(root, &screen_w, &screen_h))
    return false;

  apply_overlay_layout(screen_w, screen_h);
  const ShelluiOverlaySnapshot snap = shellui_overlay_snapshot();
  const max::Settings &cfg = snap.settings;

  RemoveGameWidget(REMOVE_ALL_OVERLAYS);
  (void)ensure_cpu_sampler(cfg);

  if (!cfg.overlay_enabled) {
    max::shellui::shellui_overlay_notify_rebuilt(snap);
    return true;
  }

  if (!max::shellui::shellui_create_enabled_overlay_widgets(snap)) {
    RemoveGameWidget(REMOVE_ALL_OVERLAYS);
    return false;
  }

  const ShelluiOverlaySnapshot built_snap = shellui_overlay_snapshot();
  max::shellui::shellui_overlay_notify_rebuilt(built_snap);

  const max::shellui::OverlayBarMetricsInput placeholders{
      .fps = cfg.overlay_fps ? "--" : nullptr,
      .cpu_temp = (cfg.overlay_cpu || cfg.all_cpu_usage) ? "--C" : nullptr,
      .cpu_usage = (cfg.overlay_cpu || cfg.all_cpu_usage) ? "--%" : nullptr,
      .gpu_temp = cfg.overlay_gpu ? "--C" : nullptr,
      .gpu_usage = cfg.overlay_gpu ? "--%" : nullptr,
      .ram = cfg.overlay_ram ? "---- MB" : nullptr,
      .ip = cfg.overlay_ip ? "---.---.---.---" : nullptr,
      .fan = cfg.overlay_fan ? "--%" : nullptr,
      .time_str = cfg.overlay_time ? "--:--:--" : nullptr,
  };
  max::shellui::shellui_overlay_bar_cache().apply_frame(
      built_snap.settings, built_snap.layout, placeholders,
      max::shellui::shellui_overlay_mono_ops());
  return true;
}

bool sample_cpu_usage(const max::Settings &cfg, char *cpu_usage,
                      size_t cpu_usage_sz) {
  CpuUsageSampler *sampler = ensure_cpu_sampler(cfg);
  if (!sampler)
    return false;

  float usage[kCpuCores] = {};
  constexpr int kMaxAttempts = 4;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    ThreadUsageBank &bank = sampler->banks[sampler->current_bank];
    bank.thread_count = kMaxProcThreads;
    if (sceKernelGetCpuUsage(bank.threads, &bank.thread_count))
      continue;

    if (&sceKernelClockGettime)
      sceKernelClockGettime(kClockIdRealtime, &bank.current_time);
    else
      bank.current_time = {};
    sampler->current_bank = !sampler->current_bank;

    if (sampler->banks[sampler->current_bank].thread_count <= 0)
      continue;

    calc_cpu_usage(sampler->idle_tid, &sampler->banks[!sampler->current_bank],
                   &sampler->banks[sampler->current_bank], usage);

    if (cfg.all_cpu_usage) {
      std::snprintf(
          cpu_usage, cpu_usage_sz,
          "%2.0f%% %2.0f%% %2.0f%% %2.0f%% %2.0f%% %2.0f%% %2.0f%% %2.0f%%",
          usage[0], usage[1], usage[2], usage[3], usage[4], usage[5], usage[6],
          usage[7]);
    } else {
      float avg = 0.0f;
      for (int i = 0; i < kCpuCores; ++i)
        avg += usage[i];
      avg /= static_cast<float>(kCpuCores);
      std::snprintf(cpu_usage, cpu_usage_sz, "%.0f%%", avg);
    }
    return true;
  }
  std::snprintf(cpu_usage, cpu_usage_sz, "--%%");
  return false;
}

struct FgngSample {
  float native_fps = 0.0f;
  float shown_fps = 0.0f;
};

class FgngStatusTracker {
  static constexpr long long kMaxAgeSec = 5;
  int app_ = -1;
  long long flips_ = 0;
  long long sampled_sec_ = 0;
  long long advanced_sec_ = 0;

public:
  FgngSample sample(int app_id, long long now_sec, const char *status) {
    if (app_id <= 0 || !status || !std::strstr(status, "\nstate=running\n")) {
      *this = {};
      return {};
    }
    const char *count = std::strstr(status, "\nflips_seen=");
    const char *rates = std::strstr(status, "\ngame_fps=");
    long long current = 0;
    FgngSample fps{};
    char end = '\0';
    if (!count || !rates ||
        std::sscanf(count, "\nflips_seen=%18lld%c", &current, &end) != 2 ||
        end != '\n' || current <= 0 ||
        std::sscanf(rates, "\ngame_fps=%6f shown_fps=%6f%c", &fps.native_fps,
                    &fps.shown_fps, &end) != 3 ||
        end != '\n' ||
        !(fps.native_fps > 0.0f && fps.shown_fps > fps.native_fps &&
          fps.shown_fps <= 245.0f)) {
      *this = {};
      return {};
    }
    if (app_id != app_ || current < flips_ || now_sec < sampled_sec_ ||
        now_sec - sampled_sec_ > kMaxAgeSec) {
      advanced_sec_ = 0;
    } else if (current > flips_) {
      advanced_sec_ = now_sec;
    }
    app_ = app_id;
    flips_ = current;
    sampled_sec_ = now_sec;
    return (advanced_sec_ > 0 && now_sec - advanced_sec_ <= kMaxAgeSec)
               ? fps
               : FgngSample{};
  }
};

void format_fps_text(char *buf, size_t buf_sz) {
  if (!buf || buf_sz == 0)
    return;
  MaxFpsSample sample{};
  const bool have_sample = (max_fps_read(&sample) == 0 && sample.valid);
  OrbisKernelTimespec ts{};
  const long long now_sec =
      (&sceKernelClockGettime &&
       sceKernelClockGettime(4 /* CLOCK_MONOTONIC */, &ts) == 0)
          ? static_cast<long long>(ts.tv_sec)
          : static_cast<long long>(std::time(nullptr));
  static FgngStatusTracker s_fgng;
  char fgng_buf[1024]{};
  const int app_id = have_sample ? sample.pid : 0;
  if (app_id > 0) {
    FILE *fp = std::fopen("/user/data/ps5-fg-ng/status.txt", "r");
    if (!fp)
      fp = std::fopen("/data/ps5-fg-ng/status.txt", "r");
    if (fp) {
      const size_t n = std::fread(fgng_buf, 1, sizeof(fgng_buf) - 1, fp);
      fgng_buf[n] = '\0';
      std::fclose(fp);
    }
  }
  const FgngSample fgng = s_fgng.sample(app_id, now_sec, fgng_buf);
  if (fgng.shown_fps >= 1.0f && fgng.native_fps >= 1.0f) {
    std::snprintf(buf, buf_sz, "%d (%d)",
                  static_cast<int>(fgng.shown_fps + 0.5f),
                  static_cast<int>(fgng.native_fps + 0.5f));
    return;
  }
  if (have_sample && sample.fps >= 1.0f) {
    max::shellui::format_fps_value(sample.fps, true, buf, buf_sz);
    return;
  }
  // Hardware /dev/dce fallback via shared libmax_fps::DceSource (dual-ABI + EBADF recovery).
  static max::fps::DceSource s_dce;
  static bool s_ioctl_bound = false;
  static uint64_t s_prev_flips = 0;
  static uint64_t s_prev_ns = 0;
  static float s_last_dce_fps = 0.0f;
  if (!s_ioctl_bound) {
    s_dce.set_ioctl_fn([](int fd, unsigned long req, void *arg) -> int {
      return ioctl(fd, static_cast<int>(req), arg);
    });
    s_ioctl_bound = true;
  }
  uint64_t flips = 0;
  if (s_ioctl_bound && s_dce.sample(&flips)) {
    OrbisKernelTimespec ts{};
    if (&sceKernelClockGettime &&
        sceKernelClockGettime(4 /* CLOCK_MONOTONIC */, &ts) == 0) {
      const uint64_t now_ns =
          static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
          static_cast<uint64_t>(ts.tv_nsec);
      if (s_prev_ns != 0 && now_ns > s_prev_ns) {
        const double dt = static_cast<double>(now_ns - s_prev_ns) * 1e-9;
        if (dt >= 0.25) {
          if (flips >= s_prev_flips) {
            const float raw = static_cast<float>(
                static_cast<double>(flips - s_prev_flips) / dt);
            if (raw >= 1.0f && raw <= 245.0f)
              s_last_dce_fps = raw;
          }
          s_prev_flips = flips;
          s_prev_ns = now_ns;
        }
      } else {
        s_prev_flips = flips;
        s_prev_ns = now_ns;
      }
    }
  }
  max::shellui::format_fps_value(s_last_dce_fps, s_last_dce_fps >= 1.0f, buf,
                                 buf_sz);
}

void update_overlay_metrics(const max::Settings &cfg) {
  if (!cfg.overlay_enabled) {
    g_overlay.cpu_sampler.reset();
    return;
  }

  (void)sample_cpu_usage(cfg, g_overlay.cpu_usage, sizeof(g_overlay.cpu_usage));
  if (!cfg.all_cpu_usage && (cfg.overlay_cpu)) {
    int cpu_mhz = 0;
    int core_clocks[16] = {};
    if (sceKernelGetCpuCoreClock && sceKernelGetCpuCoreClock(core_clocks) == 0) {
      for (int c = 0; c < 16; ++c) {
        if (core_clocks[c] > cpu_mhz)
          cpu_mhz = core_clocks[c];
      }
    }
    if (cpu_mhz <= 0 && sceKernelGetCpuFrequency) {
      const long hz = sceKernelGetCpuFrequency();
      if (hz > 0)
        cpu_mhz = static_cast<int>(hz / 1000000L);
    }
    if (cpu_mhz > 0) {
      const size_t len = std::strlen(g_overlay.cpu_usage);
      if (len + 12 < sizeof(g_overlay.cpu_usage)) {
        std::snprintf(g_overlay.cpu_usage + len, sizeof(g_overlay.cpu_usage) - len,
                      " @%.1fG", static_cast<float>(cpu_mhz) / 1000.0f);
      }
    }
  }

  if (cfg.overlay_ram) {
    PageTableMemory ram{};
    PageTableMemory vram{};
    const bool has_ram = read_page_table_stats(kVmSystem, kPageTableRam, &ram);
    const bool has_vram = read_page_table_stats(kVmSystem, kPageTableVram, &vram);
    if (has_ram && has_vram && vram.total > 0) {
      std::snprintf(g_overlay.ram_str, sizeof(g_overlay.ram_str), "%uM V:%uM",
                    static_cast<unsigned>(ram.used),
                    static_cast<unsigned>(vram.used));
    } else if (has_ram) {
      std::snprintf(g_overlay.ram_str, sizeof(g_overlay.ram_str), "%u MB",
                    static_cast<unsigned>(ram.used));
    }
  }

  if (cfg.overlay_gpu) {
    int soc_temp = -1;
    const bool has_soc = (sceKernelGetSocSensorTemperature(0, &soc_temp) == 0);
    max::shellui::format_temp_value(has_soc ? soc_temp : -1,
                                    cfg.overlay_fahrenheit, g_overlay.gpu_temp,
                                    sizeof(g_overlay.gpu_temp));
    PageTableMemory vram{};
    uint32_t gpu_mhz = 0;
    {
      uint32_t soc_clocks[32] = {};
      if (sceKernelGetSocClock(soc_clocks) == 0)
        gpu_mhz = soc_clocks[20]; // GFXCLK
    }
    if (read_page_table_stats(kVmSystem, kPageTableVram, &vram)) {
      const float pct =
          (vram.total > 0)
              ? (static_cast<float>(vram.used) /
                 static_cast<float>(vram.total)) *
                    100.0f
              : 0.0f;
      if (gpu_mhz > 0) {
        std::snprintf(g_overlay.gpu_usage, sizeof(g_overlay.gpu_usage),
                      "%.0f%% %uM", pct, gpu_mhz);
      } else {
        std::snprintf(g_overlay.gpu_usage, sizeof(g_overlay.gpu_usage), "%.0f%%",
                      pct);
      }
    } else if (gpu_mhz > 0) {
      max::shellui::format_clock_mhz(static_cast<int>(gpu_mhz),
                                     g_overlay.gpu_usage,
                                     sizeof(g_overlay.gpu_usage));
    }
  }

  if (cfg.overlay_ip)
    (void)max_net_get_ip_address(g_overlay.ip_address,
                                   sizeof(g_overlay.ip_address));

  if (cfg.overlay_cpu || cfg.all_cpu_usage) {
    int cpu_t = -1;
    const bool has_cpu = (sceKernelGetCpuTemperature(&cpu_t) == 0);
    max::shellui::format_temp_value(has_cpu ? cpu_t : -1,
                                    cfg.overlay_fahrenheit, g_overlay.cpu_temp,
                                    sizeof(g_overlay.cpu_temp));
  }

  if (cfg.overlay_fan) {
    uint16_t duty = 0;
    uint64_t chassis = 0;
    char base[16] = "--%";
    if (sceKernelGetCurrentFanDuty &&
        sceKernelGetCurrentFanDuty(&duty, &chassis) == 0) {
      std::snprintf(base, sizeof(base), "%.0f%%",
                    static_cast<double>(duty) * 100.0 / 1024.0);
    }
    float power_w = -1.0f;
    if (sceKernelGetSocPowerConsumption) {
      struct {
        uint32_t u32[28];
      } sample{};
      if (sceKernelGetSocPowerConsumption(&sample) == 0) {
        uint32_t total_mw = 0;
        for (int lane = 0; lane < 8; ++lane)
          total_mw += sample.u32[lane * 3];
        if (total_mw > 0)
          power_w = static_cast<float>(total_mw) / 1000.0f;
      }
    }
    int ssd_temp = 0;
    const bool has_ssd =
        sceKernelGetSocSensorTemperature(2, &ssd_temp) == 0 &&
        ssd_temp >= 20 && ssd_temp <= 130;
    char pwr_buf[16]{};
    char ssd_buf[16]{};
    if (power_w > 0.1f)
      max::shellui::format_power_watts(power_w, pwr_buf, sizeof(pwr_buf));
    if (has_ssd)
      max::shellui::format_temp_value(ssd_temp, cfg.overlay_fahrenheit, ssd_buf,
                                      sizeof(ssd_buf));
    if (power_w > 0.1f && has_ssd) {
      std::snprintf(g_overlay.fan_str, sizeof(g_overlay.fan_str), "%s %s SSD:%s",
                    base, pwr_buf, ssd_buf);
    } else if (power_w > 0.1f) {
      std::snprintf(g_overlay.fan_str, sizeof(g_overlay.fan_str), "%s %s", base,
                    pwr_buf);
    } else if (has_ssd) {
      std::snprintf(g_overlay.fan_str, sizeof(g_overlay.fan_str), "%s SSD:%s",
                    base, ssd_buf);
    } else {
      std::snprintf(g_overlay.fan_str, sizeof(g_overlay.fan_str), "%s", base);
    }
  }
}

bool overlay_structure_changed(const max::Settings &a,
                               const max::Settings &b) {
  return a.overlay_enabled != b.overlay_enabled ||
         a.overlay_background != b.overlay_background ||
         a.overlay_fps != b.overlay_fps || a.overlay_cpu != b.overlay_cpu ||
         a.all_cpu_usage != b.all_cpu_usage ||
         a.overlay_gpu != b.overlay_gpu || a.overlay_ram != b.overlay_ram ||
         a.overlay_ip != b.overlay_ip || a.overlay_fan != b.overlay_fan ||
         a.overlay_time != b.overlay_time ||
         a.overlay_font_size != b.overlay_font_size ||
         a.overlay_pos != b.overlay_pos ||
         a.overlay_align != b.overlay_align ||
         a.overlay_offset_x != b.overlay_offset_x ||
         a.overlay_offset_y != b.overlay_offset_y ||
         a.overlay_fahrenheit != b.overlay_fahrenheit ||
         a.overlay_uptime != b.overlay_uptime ||
         a.overlay_label_r != b.overlay_label_r ||
         a.overlay_label_g != b.overlay_label_g ||
         a.overlay_label_b != b.overlay_label_b ||
         a.overlay_value_r != b.overlay_value_r ||
         a.overlay_value_g != b.overlay_value_g ||
         a.overlay_value_b != b.overlay_value_b ||
         a.overlay_bg_r != b.overlay_bg_r ||
         a.overlay_bg_g != b.overlay_bg_g ||
         a.overlay_bg_b != b.overlay_bg_b ||
         a.overlay_bg_a != b.overlay_bg_a;
}

} // namespace

namespace max::shellui {

void shellui_overlay_notify_rebuilt(const ShelluiOverlaySnapshot &snap) {
  g_overlay.built_gen = snap.generation;
  g_overlay.built_cfg = snap.settings;
  g_overlay.has_built_cfg = true;
  g_overlay.frames_until_update = 0;
  g_overlay.frames_until_fps = 0;
  if (!snap.settings.overlay_enabled ||
      (!snap.settings.overlay_cpu && !snap.settings.all_cpu_usage)) {
    g_overlay.cpu_sampler.reset();
  }
}

void shellui_overlay_set_suspended(bool suspended) {
  g_vr_poller_paused.store(suspended, std::memory_order_release);
  if (!suspended && g_overlay.inited) {
    auto &ops = shellui_overlay_mono_ops();
    shellui_overlay_bar_cache().teardown(ops);
    g_overlay.cpu_sampler.reset();
    g_overlay.has_built_cfg = false;
    g_overlay.last_gen = 0;
    g_overlay.frames_until_update = 0;
    g_overlay.frames_until_fps = 0;
  }
}

void shellui_overlay_teardown() {
  stop_vr_poller();
  auto &ops = shellui_overlay_mono_ops();
  shellui_overlay_bar_cache().teardown(ops);
  ops.reset_cached_thunks();
  g_overlay = OverlaySessionState{};
}

} // namespace max::shellui

void OnRender_Hook(MonoObject *instance) {
  max_freeze_hb_touch();
  auto &rt = max::shellui::runtime();
  shellui_startup_on_render_tick();

  if (!shellui_hooks_are_ready() ||
      !max::shellui::global_startup_coordinator().is_completed()) {
    if (rt.hooks.on_render)
      rt.hooks.on_render(instance);
    return;
  }

  /* Steady-state UI thread HomeUI reload (e.g. display-TID toggle). */
  (void)shellui_poll_home_reload();
  max::shellui::folders::run_pending_folder_edit();

  {
    static int64_t s_last_render_sec = 0;
    OrbisKernelTimespec now_ts{};
    if (sceKernelClockGettime(4 /* CLOCK_MONOTONIC */, &now_ts) == 0) {
      if (s_last_render_sec != 0 && (now_ts.tv_sec - s_last_render_sec) > 15 &&
          g_overlay.inited) {
        LOG_INFO("[Overlay] Detected suspend/resume gap (%llds); re-binding UI",
                 static_cast<long long>(now_ts.tv_sec - s_last_render_sec));
        max::shellui::shellui_overlay_set_suspended(false);
      }
      s_last_render_sec = now_ts.tv_sec;
    }
  }

  if (!g_overlay.inited) {
    if (g_overlay.frames_until_init > 0) {
      --g_overlay.frames_until_init;
    } else if (init_overlay_once()) {
      const ShelluiOverlaySnapshot init_snap = shellui_overlay_snapshot();
      g_overlay.last_gen = init_snap.generation;
      g_overlay.last_cfg = init_snap.settings;
      g_overlay.inited = true;
    }
    if (!g_overlay.inited) {
      if (rt.hooks.on_render)
        rt.hooks.on_render(instance);
      return;
    }
  }

  ShelluiOverlaySnapshot snap = shellui_overlay_snapshot();
  if (snap.generation != 0 && snap.generation != g_overlay.last_gen) {
    shellui_sync_runtime_settings(snap.settings);
    if (g_overlay.last_cfg.display_tids != snap.settings.display_tids) {
      shellui_request_home_reload();
    }
    const max::Settings &compare_cfg =
        g_overlay.has_built_cfg ? g_overlay.built_cfg : g_overlay.last_cfg;
    if (!g_overlay.has_built_cfg ||
        overlay_structure_changed(compare_cfg, snap.settings)) {
      rebuild_overlay_bar();
      snap = shellui_overlay_snapshot();
    } else {
      /* Alignment or order changed without recreating widgets; repack now. */
      g_overlay.frames_until_fps = 0;
    }
    g_overlay.last_gen = snap.generation;
    g_overlay.last_cfg = snap.settings;
  }

  const max::Settings &cfg = snap.settings;
  ensure_vr_poller_started();
  max::shellui::quick_drawer::tick_on_render(g_overlay.vr_hidden);
  max::shellui::music_focus::tick_spectrum_frame();
  if (g_overlay.frames_until_vr_check <= 0) {
    g_overlay.frames_until_vr_check = kOverlayUpdateIntervalFrames;
    max::shellui::music_focus::poll_live_update();
    max::shellui::toolbox_hero::poll_live_update();
    const bool next_vr = g_vr_active_flag.load(std::memory_order_relaxed);
    if (next_vr != g_overlay.vr_hidden) {
      g_overlay.vr_hidden = next_vr;
      if (next_vr) {
        max::shellui::shellui_overlay_bar_cache().teardown(
            max::shellui::shellui_overlay_mono_ops());
      } else {
        g_overlay.has_built_cfg = false;
      }
    }
  } else {
    --g_overlay.frames_until_vr_check;
  }

  if (cfg.overlay_enabled && !g_overlay.vr_hidden) {
    if (g_overlay.frames_until_update <= 0) {
      update_overlay_metrics(cfg);
      g_overlay.frames_until_update = kOverlayUpdateIntervalFrames;
    } else {
      --g_overlay.frames_until_update;
    }

    if (g_overlay.frames_until_fps <= 0) {
      if (cfg.overlay_fps)
        format_fps_text(g_overlay.fps_str, sizeof(g_overlay.fps_str));
      else
        g_overlay.fps_str[0] = '\0';

      if (cfg.overlay_time) {
        struct SceRtcDateTime {
          uint16_t year;
          uint16_t month;
          uint16_t day;
          uint16_t hour;
          uint16_t minute;
          uint16_t second;
          uint32_t microsecond;
        };
        using FnRtcLocal = int (*)(SceRtcDateTime *);
        static FnRtcLocal s_rtc_local = nullptr;
        static bool s_rtc_probed = false;
        if (!s_rtc_probed) {
          s_rtc_probed = true;
          int rtc_mod = -1;
          uint32_t dyn_h = 0;
          if (void *sym = ::dlsym(RTLD_DEFAULT, "sceRtcGetCurrentClockLocalTime")) {
            s_rtc_local = reinterpret_cast<FnRtcLocal>(sym);
          }
#if !defined(PS4) && !defined(MAX_HOST_TEST)
          const pid_t pid = getpid();
          auto try_resolve_handle = [&](uint32_t h) -> FnRtcLocal {
            if (h == 0)
              return nullptr;
            intptr_t r = kernel_dynlib_dlsym(pid, h, "sceRtcGetCurrentClockLocalTime");
            if (r > 0)
              return reinterpret_cast<FnRtcLocal>(r);
            r = kernel_dynlib_resolve(pid, h, "ZPD1YOKI+Kw");
            if (r > 0)
              return reinterpret_cast<FnRtcLocal>(r);
            return nullptr;
          };
          if (!s_rtc_local &&
              kernel_dynlib_handle(pid, "libSceRtc.sprx", &dyn_h) == 0 &&
              dyn_h != 0) {
            s_rtc_local = try_resolve_handle(dyn_h);
          }
#endif
          if (!s_rtc_local) {
            // SceShellUI runs inside a sandbox with a randomized system mount
            // (/<rand>/common/lib/libSceRtc.sprx); scan / before falling back.
            const std::vector<std::string> candidates =
                find_sandbox_sprx_candidates("common/lib/libSceRtc.sprx");
            for (const std::string &p : candidates) {
              rtc_mod = sceKernelLoadStartModule(p.c_str(), 0, nullptr, 0,
                                                 nullptr, nullptr);
              if (rtc_mod >= 0)
                break;
            }
            if (rtc_mod >= 0) {
              void *addr = nullptr;
              if (sceKernelDlsym(rtc_mod, "sceRtcGetCurrentClockLocalTime",
                                 &addr) == 0 &&
                  addr != nullptr) {
                s_rtc_local = reinterpret_cast<FnRtcLocal>(addr);
              }
#if !defined(PS4) && !defined(MAX_HOST_TEST)
              if (!s_rtc_local) {
                s_rtc_local = try_resolve_handle(static_cast<uint32_t>(rtc_mod));
              }
#endif
            }
          }
          LOG_INFO("[overlay] libSceRtc mod=%d dyn_h=%u local_clock_ok=%d",
                   rtc_mod, dyn_h, s_rtc_local != nullptr ? 1 : 0);
        }
        int cur_hour = 0;
        int cur_min = 0;
        int cur_sec = 0;
        bool have_time = false;
        if (s_rtc_local) {
          SceRtcDateTime dt{};
          if (s_rtc_local(&dt) == 0 && dt.hour < 24 && dt.minute < 60 &&
              dt.second < 60) {
            cur_hour = dt.hour;
            cur_min = dt.minute;
            cur_sec = dt.second;
            have_time = true;
          }
        }
        if (!have_time) {
          struct timeval tv {};
          struct timezone tz {};
          std::time_t now = 0;
          if (::gettimeofday(&tv, &tz) == 0) {
            now = tv.tv_sec;
          } else {
            now = std::time(nullptr);
          }
          struct tm tm_now {};
          bool have_tm = (::localtime_r(&now, &tm_now) != nullptr);
          if (have_tm && tm_now.tm_gmtoff == 0 && tz.tz_minuteswest != 0) {
            const std::time_t local_sec =
                now - static_cast<std::time_t>(tz.tz_minuteswest) * 60;
            have_tm = (::gmtime_r(&local_sec, &tm_now) != nullptr);
          }
          if (have_tm) {
            cur_hour = tm_now.tm_hour;
            cur_min = tm_now.tm_min;
            cur_sec = tm_now.tm_sec;
            have_time = true;
          }
        }
        if (have_time) {
          const int h12 = (cur_hour % 12 == 0) ? 12 : (cur_hour % 12);
          const char *ampm = (cur_hour >= 12) ? "PM" : "AM";
          std::snprintf(g_overlay.time_str, sizeof(g_overlay.time_str),
                        "%02d:%02d:%02d %s", h12, cur_min, cur_sec, ampm);
        } else {
          std::snprintf(g_overlay.time_str, sizeof(g_overlay.time_str),
                        "--:--:--");
        }
      } else {
        g_overlay.time_str[0] = '\0';
      }

      const max::shellui::OverlayBarMetricsInput metrics{
          .fps = cfg.overlay_fps ? g_overlay.fps_str : nullptr,
          .cpu_temp = (cfg.overlay_cpu || cfg.all_cpu_usage)
                          ? g_overlay.cpu_temp
                          : nullptr,
          .cpu_usage = (cfg.overlay_cpu || cfg.all_cpu_usage)
                           ? g_overlay.cpu_usage
                           : nullptr,
          .gpu_temp = cfg.overlay_gpu ? g_overlay.gpu_temp : nullptr,
          .gpu_usage = cfg.overlay_gpu ? g_overlay.gpu_usage : nullptr,
          .ram = cfg.overlay_ram ? g_overlay.ram_str : nullptr,
          .ip = cfg.overlay_ip ? g_overlay.ip_address : nullptr,
          .fan = cfg.overlay_fan ? g_overlay.fan_str : nullptr,
          .time_str = cfg.overlay_time ? g_overlay.time_str : nullptr,
      };
      max::shellui::shellui_overlay_bar_cache().apply_frame(
          cfg, snap.layout, metrics, max::shellui::shellui_overlay_mono_ops());
      g_overlay.frames_until_fps = kFpsUpdateIntervalFrames;
    } else {
      --g_overlay.frames_until_fps;
    }
  } else {
    g_overlay.cpu_sampler.reset();
  }

  if (rt.hooks.on_render)
    rt.hooks.on_render(instance);

  /*
   * Application.Update lays out UI3.ProgressBar before it returns. The polls
   * write Progress plus a deepened OuterBarColor and InnerBarColor, then
   * Widget.LayoutIfNeeded so the fill width matches the percentage before present.
   * UpdateProgressPanel has no per-frame Progress writer of its own.
   */
  shellui_poll_cheat_progress();
  shellui_poll_plugin_progress();
}
