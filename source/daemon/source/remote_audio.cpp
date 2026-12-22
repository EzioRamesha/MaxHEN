/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Remote Music Player: links libSceAudioOut directly in daemon, attaches to
 * the foreground ShellUI/game PID so audio is unmuted by PS5 focus policy,
 * and plays 48kHz stereo S16 PCM chunks without writing to disk.
 */
#include "remote_audio.hpp"
#include "daemon_ops.hpp"
#include "max_thread.hpp"

#include <max/audio_relay.h>
#include <max/log.h>
#include <max/proc_query.h>

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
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
constexpr uint16_t kShelluiAudioPort = MAX_AUDIO_RELAY_PORT;
constexpr uint32_t kRelayMagic = MAX_AUDIO_RELAY_MAGIC;
constexpr uint32_t kRelayCmdPcm = MAX_AUDIO_RELAY_CMD_PCM;
constexpr uint32_t kRelayCmdVol = MAX_AUDIO_RELAY_CMD_VOL;
constexpr uint32_t kRelayCmdStop = MAX_AUDIO_RELAY_CMD_STOP;
constexpr uint32_t kRelayCmdMeta = MAX_AUDIO_RELAY_CMD_META;

using RelayMetaPayload = max_audio_relay_meta_t;
using RelayHeader = max_audio_relay_header_t;

int g_relay_fd = -1;
int g_relay_last_vol = -1;

bool send_all_fd(int fd, const void *data, size_t len) {
  const auto *p = static_cast<const uint8_t *>(data);
  size_t sent = 0;
  while (sent < len) {
    const ssize_t n = ::send(fd, p + sent, len - sent, MSG_NOSIGNAL);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    return false;
  }
  return true;
}

bool send_relay_pkt(int fd, uint32_t cmd, const void *payload, uint32_t len) {
  const RelayHeader hdr{kRelayMagic, cmd, len};
  if (!send_all_fd(fd, &hdr, sizeof(hdr)))
    return false;
  if (len > 0 && payload && !send_all_fd(fd, payload, len))
    return false;
  return true;
}

int connect_shellui_relay() {
  if (g_relay_fd >= 0)
    return g_relay_fd;
  const int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0)
    return -1;
  const int one = 1;
  (void)::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
  (void)::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  struct timeval tv {0, 500000};
  (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(kShelluiAudioPort);
  if (::connect(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0) {
    ::close(s);
    return -1;
  }
  g_relay_fd = s;
  g_relay_last_vol = -1;
  return s;
}

void close_shellui_relay() {
  if (g_relay_fd >= 0) {
    (void)send_relay_pkt(g_relay_fd, kRelayCmdStop, nullptr, 0);
    ::close(g_relay_fd);
    g_relay_fd = -1;
    g_relay_last_vol = -1;
  }
}

std::mutex g_mtx;
std::condition_variable g_cv;
std::vector<uint8_t> g_ring(kRingCapacity);
size_t g_rpos = 0;
size_t g_wpos = 0;
size_t g_used = 0;

uint64_t g_gen = 0;
uint64_t g_played_bytes = 0;
uint64_t g_duration_ms = 0;
uint64_t g_seek_base_ms = 0;
uint64_t g_remote_cmd_seq = 0;
std::string g_remote_cmd;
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
        if (g_relay_fd >= 0)
          close_shellui_relay();
        if (g_port_handle >= 0) {
          ++idle_ticks;
          if (idle_ticks > 20)
            close_port_locked();
        }
        g_cv.wait_for(lk, std::chrono::milliseconds(200));
      }
      idle_ticks = 0;

      const int cur_vol = g_volume;
      int relay = connect_shellui_relay();
      if (relay >= 0) {
        if (g_port_handle >= 0)
          close_port_locked();
        g_error.clear();
        g_port_info = "shellui:9081 (TV/HDMI)";
        if (g_used >= kFrameBytes && !g_paused) {
          const size_t first = std::min(kFrameBytes, kRingCapacity - g_rpos);
          std::memcpy(frame.data(), g_ring.data() + g_rpos, first);
          if (first < kFrameBytes) {
            std::memcpy(frame.data() + first, g_ring.data(), kFrameBytes - first);
          }
          g_rpos = (g_rpos + kFrameBytes) % kRingCapacity;
          g_used -= kFrameBytes;
          g_played_bytes += kFrameBytes;
          have_audio = true;
        } else if (g_used > 0 && !g_paused) {
          const size_t rem = g_used;
          const size_t first = std::min(rem, kRingCapacity - g_rpos);
          std::memcpy(frame.data(), g_ring.data() + g_rpos, first);
          if (first < rem) {
            std::memcpy(frame.data() + first, g_ring.data(), rem - first);
          }
          std::memset(frame.data() + rem, 0, kFrameBytes - rem);
          g_rpos = (g_rpos + rem) % kRingCapacity;
          g_used = 0;
          g_played_bytes += rem;
          have_audio = true;
        }
        uint64_t elapsed_ms =
            g_seek_base_ms + ((g_played_bytes * 1000ULL) / (kSampleRate * 4ULL));
        if (g_duration_ms > 0 && elapsed_ms > g_duration_ms)
          elapsed_ms = g_duration_ms;
        const RelayMetaPayload meta{
            elapsed_ms,
            g_duration_ms,
            static_cast<uint8_t>(g_playing ? 1 : 0),
            static_cast<uint8_t>(g_paused ? 1 : 0),
            static_cast<uint8_t>(std::clamp(cur_vol, 0, 100)),
            0,
        };
        lk.unlock();

        static int meta_div = 0;
        if (++meta_div >= 8) {
          meta_div = 0;
          (void)send_relay_pkt(relay, kRelayCmdMeta, &meta, sizeof(meta));
        }

        if (cur_vol != g_relay_last_vol) {
          const int32_t v32 = cur_vol;
          if (!send_relay_pkt(relay, kRelayCmdVol, &v32, sizeof(v32))) {
            close_shellui_relay();
            continue;
          }
          g_relay_last_vol = cur_vol;
        }
        if (!have_audio)
          std::memset(frame.data(), 0, kFrameBytes);
        if (!send_relay_pkt(relay, kRelayCmdPcm, frame.data(), kFrameBytes)) {
          close_shellui_relay();
          ::usleep(20 * 1000);
        }
        continue;
      }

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
    (void)max::daemon::spawn_detached_with_stack(audio_worker);
  }
}

} // namespace

void start(uint64_t gen, const std::string &title, uint64_t duration_ms,
           uint64_t seek_base_ms) {
  std::lock_guard<std::mutex> lk(g_mtx);
  ensure_thread_locked();
  g_gen = gen;
  g_title = title;
  g_duration_ms = duration_ms;
  g_seek_base_ms = seek_base_ms;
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

void toggle_pause() {
  std::lock_guard<std::mutex> lk(g_mtx);
  if (!g_playing)
    return;
  g_paused = !g_paused;
  if (!g_paused)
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
  g_duration_ms = 0;
  g_seek_base_ms = 0;
  g_title.clear();
  g_cv.notify_all();
}

void seek_reset(uint64_t new_gen, uint64_t seek_base_ms) {
  std::lock_guard<std::mutex> lk(g_mtx);
  g_gen = new_gen;
  g_seek_base_ms = seek_base_ms;
  g_played_bytes = 0;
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

const char *remote_cmd_name(RemoteCmd cmd) noexcept {
  switch (cmd) {
  case RemoteCmd::TogglePause:
    return "toggle_pause";
  case RemoteCmd::Next:
    return "next";
  case RemoteCmd::Prev:
    return "prev";
  case RemoteCmd::None:
  default:
    return "";
  }
}

void queue_remote_cmd(RemoteCmd cmd) {
  const char *name = remote_cmd_name(cmd);
  if (!name || name[0] == '\0')
    return;
  std::lock_guard<std::mutex> lk(g_mtx);
  g_remote_cmd = name;
  g_remote_cmd_seq += 1;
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
  s.duration_ms = g_duration_ms;
  s.elapsed_ms = g_seek_base_ms + s.played_ms;
  if (s.duration_ms > 0 && s.elapsed_ms > s.duration_ms)
    s.elapsed_ms = s.duration_ms;
  s.remote_cmd_seq = g_remote_cmd_seq;
  s.remote_cmd = g_remote_cmd;
  s.volume = g_volume;
  s.title = g_title;
  s.error = g_error;
  s.port_info = g_port_info;
  return s;
}

} // namespace max::daemon::remote_audio
