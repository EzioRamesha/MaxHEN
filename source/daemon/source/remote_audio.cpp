/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Remote Music Player: links libSceAudioOut directly in daemon, attaches to
 * the foreground ShellUI/game PID so audio is unmuted by PS5 focus policy,
 * and plays 48kHz stereo S16 PCM chunks without writing to disk.
 */
#include "remote_audio.hpp"
#include "daemon_ops.hpp"

#include <max/log.h>
#include <max/proc_query.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
int sceAudioOutInit(void);
int sceAudioOutAttachToApplicationByPid(int pid);
int sceAudioOutDetachFromApplicationByPid(int pid);
int sceAudioOutOpen(int userId, int type, int index, uint32_t len,
                    uint32_t freq, uint32_t param);
int sceAudioOutOutput(int handle, const void *ptr);
int sceAudioOutSetVolume(int handle, int flag, int *vol);
int sceAudioOutClose(int handle);
int sceUserServiceGetForegroundUser(int32_t *userId);

struct SceAudioOutPortState {
  uint16_t output;
  uint8_t channel;
  uint8_t reserved8_1;
  int16_t volume;
  uint16_t rerouteCounter;
  uint64_t flag;
};
int sceAudioOutGetPortState(int handle, SceAudioOutPortState *state);
}

namespace max::daemon::remote_audio {
namespace {

constexpr uint32_t kSampleRate = 48000;
constexpr uint32_t kFrameSamples = 1024;
constexpr size_t kFrameBytes = kFrameSamples * 4; // S16 stereo = 4 bytes/frame
constexpr size_t kRingCapacity = 48000 * 4 * 5;   // 5 seconds = 960 KB

std::mutex g_mtx;
std::condition_variable g_cv;
std::vector<uint8_t> g_ring(kRingCapacity);
size_t g_rpos = 0;
size_t g_wpos = 0;
size_t g_used = 0;

uint64_t g_gen = 0;
uint64_t g_played_bytes = 0;
bool g_playing = false;
bool g_paused = false;
int g_volume = 85;
std::string g_title;
bool g_thread_started = false;
bool g_audio_inited = false;
int g_port_handle = -1;
int g_attached_pid = -1;
bool g_logged_out = false;
std::string g_error;
std::string g_port_info;

void apply_hw_volume(int handle, int vol_0_100) {
  if (handle < 0)
    return;
  const int v = (std::clamp(vol_0_100, 0, 100) * 32768) / 100;
  int vol[8] = {v, v, v, v, v, v, v, v};
  (void)sceAudioOutSetVolume(handle, 0x3, vol);
}

int resolve_focus_pid() {
  return get_game_pid();
}

void attach_focus_pid_locked(int target_pid) {
  if (target_pid <= 0 || g_attached_pid == target_pid)
    return;
  if (g_attached_pid > 0)
    (void)sceAudioOutDetachFromApplicationByPid(g_attached_pid);
  const int arc = sceAudioOutAttachToApplicationByPid(target_pid);
  LOG_INFO("remote_audio: attach pid=%d rc=0x%08x", target_pid,
           static_cast<unsigned>(arc));
  g_attached_pid = (arc == 0) ? target_pid : -1;
}

int open_port_locked() {
  if (g_port_handle >= 0)
    return g_port_handle;
  if (!g_audio_inited) {
    const int irc = sceAudioOutInit();
    LOG_INFO("remote_audio: sceAudioOutInit rc=0x%08x",
             static_cast<unsigned>(irc));
    g_audio_inited = true;
  }

  const int target_pid = resolve_focus_pid();
  if (target_pid > 0) {
    attach_focus_pid_locked(target_pid);
  } else if (g_attached_pid > 0) {
    (void)sceAudioOutDetachFromApplicationByPid(g_attached_pid);
    g_attached_pid = -1;
  }

  int32_t fg_user = 0xff;
  const int fgrc = sceUserServiceGetForegroundUser(&fg_user);
  if (fgrc != 0 || fg_user < 0)
    fg_user = 0xff;

  // Prefer BGM (type 1) so background music plays over HDMI/TV even on Home/ShellUI;
  // fall back to MAIN (type 0) when attached to a running game or system-wide.
  const struct {
    int uid;
    int type;
  } attempts[] = {
      {fg_user, 1}, // BGM (foreground user)
      {0xff, 1},    // BGM (system/everyone)
      {fg_user, 0}, // MAIN (foreground user)
      {0xff, 0},    // MAIN (system/everyone)
      {fg_user, 3}, // PERSONAL
  };

  int fallback_h = -1;
  std::string fallback_info;
  int last_rc = -1;

  for (const auto &a : attempts) {
    const int h = sceAudioOutOpen(a.uid, a.type, 0, kFrameSamples, kSampleRate, 1);
    if (h < 0) {
      last_rc = h;
      continue;
    }
    apply_hw_volume(h, g_volume);
    SceAudioOutPortState st{};
    const int src = sceAudioOutGetPortState(h, &st);
    char ibuf[128];
    std::snprintf(ibuf, sizeof(ibuf),
                  "h=%d t=%d uid=0x%x pid=%d out=%u flag=0x%llx st_rc=0x%x",
                  h, a.type, static_cast<unsigned>(a.uid), target_pid,
                  static_cast<unsigned>(st.output),
                  static_cast<unsigned long long>(st.flag),
                  static_cast<unsigned>(src));
    const bool unmuted = (src == 0 && st.output != 0 && (st.flag & 1ULL) == 0);
    LOG_INFO("remote_audio: candidate %s unmuted=%d", ibuf, unmuted ? 1 : 0);

    if (unmuted) {
      if (fallback_h >= 0)
        (void)sceAudioOutClose(fallback_h);
      g_port_handle = h;
      g_logged_out = false;
      g_error.clear();
      g_port_info = ibuf;
      return h;
    }
    if (fallback_h < 0) {
      fallback_h = h;
      fallback_info = ibuf;
    } else {
      (void)sceAudioOutClose(h);
    }
  }

  if (fallback_h >= 0) {
    g_port_handle = fallback_h;
    g_logged_out = false;
    g_error.clear();
    g_port_info = fallback_info;
    return fallback_h;
  }

  char eb[96];
  std::snprintf(eb, sizeof(eb), "sceAudioOutOpen failed (0x%08x)",
                static_cast<unsigned>(last_rc));
  g_error = eb;
  g_port_info.clear();
  LOG_WARN("remote_audio: %s", g_error.c_str());
  return -1;
}

void close_port_locked() {
  if (g_port_handle >= 0) {
    (void)sceAudioOutClose(g_port_handle);
    g_port_handle = -1;
  }
  if (g_attached_pid > 0) {
    (void)sceAudioOutDetachFromApplicationByPid(g_attached_pid);
    g_attached_pid = -1;
  }
  g_port_info.clear();
}

void audio_worker() {
  std::vector<uint8_t> frame(kFrameBytes, 0);
  int idle_ticks = 0;
  int focus_check_frames = 0;

  for (;;) {
    int handle = -1;
    bool have_audio = false;

    {
      std::unique_lock<std::mutex> lk(g_mtx);
      while (!g_playing) {
        if (g_port_handle >= 0) {
          ++idle_ticks;
          if (idle_ticks > 20)
            close_port_locked();
        }
        g_cv.wait_for(lk, std::chrono::milliseconds(200));
      }
      idle_ticks = 0;

      if (++focus_check_frames >= 24) { // ~0.5s @ 48kHz
        focus_check_frames = 0;
        const int live_pid = resolve_focus_pid();
        if (live_pid > 0 && live_pid != g_attached_pid && g_port_handle >= 0) {
          LOG_INFO("remote_audio: focus pid changed %d -> %d, reopening port",
                   g_attached_pid, live_pid);
          close_port_locked();
        }
      }

      handle = open_port_locked();

      if (handle >= 0 && !g_paused && g_used >= kFrameBytes) {
        const size_t first = std::min(kFrameBytes, kRingCapacity - g_rpos);
        std::memcpy(frame.data(), g_ring.data() + g_rpos, first);
        if (first < kFrameBytes) {
          std::memcpy(frame.data() + first, g_ring.data(), kFrameBytes - first);
        }
        g_rpos = (g_rpos + kFrameBytes) % kRingCapacity;
        g_used -= kFrameBytes;
        g_played_bytes += kFrameBytes;
        have_audio = true;
      }
    }

    if (handle < 0) {
      ::usleep(50 * 1000);
      continue;
    }

    if (!have_audio) {
      std::memset(frame.data(), 0, kFrameBytes);
    }

    const int orc = sceAudioOutOutput(handle, frame.data());
    if (have_audio && !g_logged_out) {
      g_logged_out = true;
      LOG_INFO("remote_audio: first sceAudioOutOutput rc=0x%08x",
               static_cast<unsigned>(orc));
    }
    if (orc < 0) {
      LOG_WARN("remote_audio: sceAudioOutOutput failed rc=0x%08x, reopening",
               static_cast<unsigned>(orc));
      std::lock_guard<std::mutex> lk(g_mtx);
      close_port_locked();
      ::usleep(20 * 1000);
    }
  }
}

void ensure_thread_locked() {
  if (!g_thread_started) {
    g_thread_started = true;
    std::thread(audio_worker).detach();
  }
}

} // namespace

void start(uint64_t gen, const std::string &title) {
  std::lock_guard<std::mutex> lk(g_mtx);
  ensure_thread_locked();
  g_gen = gen;
  g_title = title;
  g_rpos = 0;
  g_wpos = 0;
  g_used = 0;
  g_played_bytes = 0;
  g_paused = false;
  g_playing = true;
  (void)open_port_locked();
  g_cv.notify_all();
}

void pause() {
  std::lock_guard<std::mutex> lk(g_mtx);
  g_paused = true;
}

void resume() {
  std::lock_guard<std::mutex> lk(g_mtx);
  g_paused = false;
  g_cv.notify_all();
}

void stop() {
  std::lock_guard<std::mutex> lk(g_mtx);
  g_playing = false;
  g_paused = false;
  g_rpos = 0;
  g_wpos = 0;
  g_used = 0;
  g_played_bytes = 0;
  g_title.clear();
  g_cv.notify_all();
}

void seek_reset(uint64_t new_gen) {
  std::lock_guard<std::mutex> lk(g_mtx);
  g_gen = new_gen;
  g_rpos = 0;
  g_wpos = 0;
  g_used = 0;
  g_cv.notify_all();
}

void set_volume(int vol_0_100) {
  std::lock_guard<std::mutex> lk(g_mtx);
  g_volume = std::clamp(vol_0_100, 0, 100);
  apply_hw_volume(g_port_handle, g_volume);
}

bool push_pcm(uint64_t gen, const uint8_t *data, size_t len_bytes) {
  if (!data || len_bytes == 0)
    return false;
  std::lock_guard<std::mutex> lk(g_mtx);
  if (!g_playing || gen != g_gen)
    return false;
  const size_t space = kRingCapacity - g_used;
  const size_t take = std::min(len_bytes, space);
  if (take == 0)
    return false;
  const size_t first = std::min(take, kRingCapacity - g_wpos);
  std::memcpy(g_ring.data() + g_wpos, data, first);
  if (first < take) {
    std::memcpy(g_ring.data(), data + first, take - first);
  }
  g_wpos = (g_wpos + take) % kRingCapacity;
  g_used += take;
  return true;
}

Status status() {
  std::lock_guard<std::mutex> lk(g_mtx);
  Status s;
  s.ready = g_error.empty();
  s.playing = g_playing;
  s.paused = g_paused;
  s.gen = g_gen;
  s.buffered_ms = (g_used * 1000ULL) / (kSampleRate * 4ULL);
  s.played_ms = (g_played_bytes * 1000ULL) / (kSampleRate * 4ULL);
  s.volume = g_volume;
  s.title = g_title;
  s.error = g_error;
  s.port_info = g_port_info;
  return s;
}

} // namespace max::daemon::remote_audio
