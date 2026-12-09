/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) SceShellUI Remote Music audio server (:9081) + 8-channel
 * Home/Game-tile BGM mute hooks (dynamic libSceAudioOut.sprx resolution).
 */

#include "ps4_shellui_audio.hpp"

#include <max/detour.h>
#include <max/kernel_sdk.h>
#include <max/log.h>
#include <max/proc.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

extern "C" int sceKernelLoadStartModule(const char *path, size_t args,
                                        const void *argp, uint32_t flags,
                                        void *opt, int *res);

namespace max::shellui::ps4::audio {
namespace {

constexpr uint16_t kAudioPort = 9081;
constexpr uint32_t kMagic = 0x4D584155u; // "MXAU"
constexpr uint32_t kCmdPcm = 1;
constexpr uint32_t kCmdVol = 2;
constexpr uint32_t kCmdStop = 3;
constexpr uint32_t kCmdBgmMute = 4;
constexpr uint32_t kFrameSamples = 1024;
constexpr uint32_t kSampleRate = 48000;
constexpr size_t kFrameBytes = kFrameSamples * 4;

#pragma pack(push, 1)
struct PacketHeader {
  uint32_t magic;
  uint32_t cmd;
  uint32_t len;
};
#pragma pack(pop)

struct SceAudioOutOutputParam {
  int32_t handle;
  const void *ptr;
};

struct SceAudioOutPortState {
  uint16_t output;
  uint8_t channel;
  uint8_t reserved8_1;
  int16_t volume;
  uint16_t rerouteCounter;
  uint64_t flag;
};

using AudioInitFn = int (*)(void);
using AudioOpenFn = int (*)(int, int, int, uint32_t, uint32_t, uint32_t);
using AudioOutFn = int (*)(int, const void *);
using AudioOutsFn = int (*)(SceAudioOutOutputParam *, uint32_t);
using AudioSetVolFn = int (*)(int, int, int *);
using AudioGetStateFn = int (*)(int, SceAudioOutPortState *);
using AudioCloseFn = int (*)(int);
using UserFgFn = int (*)(int32_t *);

struct AudioApi {
  int mod = -1;
  AudioInitFn init = nullptr;
  AudioOpenFn open = nullptr;
  AudioOutFn output = nullptr;
  AudioOutsFn outputs = nullptr;
  AudioSetVolFn set_vol = nullptr;
  AudioGetStateFn get_state = nullptr;
  AudioCloseFn close = nullptr;
  UserFgFn get_fg_user = nullptr;
};

AudioApi g_api{};
std::atomic<bool> g_running{false};
std::atomic<bool> g_remote_playing{false};
std::atomic<bool> g_focus_mode{false};
std::atomic<int> g_active_port{-1};
pthread_t g_thread{};
bool g_thread_started = false;
int g_port_handle = -1;
int g_volume = 85;
bool g_inited = false;

DetourHandle g_audio_detour{};
DetourHandle g_audios_detour{};
DetourHandle g_vol_detour{};
AudioOutFn g_orig_audio_out = nullptr;
AudioOutsFn g_orig_audio_outs = nullptr;
AudioSetVolFn g_orig_set_vol = nullptr;
std::mutex g_mute_mu;
std::vector<int> g_muted_handles;

bool ensure_api() {
  if (g_api.mod >= 0 && g_api.open && g_api.output && g_api.set_vol)
    return true;
  int mod = get_module_handle(getpid(), "libSceAudioOut.sprx");
  if (mod < 0) {
    mod = sceKernelLoadStartModule("/system/common/lib/libSceAudioOut.sprx", 0,
                                   nullptr, 0, nullptr, nullptr);
  }
  if (mod < 0) {
    LOG_ERROR("[ps4_audio] libSceAudioOut.sprx not found (mod=0x%x)", mod);
    return false;
  }
  g_api.mod = mod;
  auto sym = [&](const char *name) -> void * {
    return reinterpret_cast<void *>(
        kernel_dynlib_dlsym(-1, static_cast<uint32_t>(mod), name));
  };
  g_api.init = reinterpret_cast<AudioInitFn>(sym("sceAudioOutInit"));
  g_api.open = reinterpret_cast<AudioOpenFn>(sym("sceAudioOutOpen"));
  g_api.output = reinterpret_cast<AudioOutFn>(sym("sceAudioOutOutput"));
  g_api.outputs = reinterpret_cast<AudioOutsFn>(sym("sceAudioOutOutputs"));
  g_api.set_vol = reinterpret_cast<AudioSetVolFn>(sym("sceAudioOutSetVolume"));
  g_api.get_state =
      reinterpret_cast<AudioGetStateFn>(sym("sceAudioOutGetPortState"));
  g_api.close = reinterpret_cast<AudioCloseFn>(sym("sceAudioOutClose"));

  int umod = get_module_handle(getpid(), "libSceUserService.sprx");
  if (umod < 0) {
    umod = sceKernelLoadStartModule("/system/common/lib/libSceUserService.sprx",
                                    0, nullptr, 0, nullptr, nullptr);
  }
  if (umod >= 0) {
    g_api.get_fg_user = reinterpret_cast<UserFgFn>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(umod), "sceUserServiceGetForegroundUser"));
  }
  return g_api.open && g_api.output && g_api.set_vol;
}

void track_muted_handle(int handle) {
  std::lock_guard<std::mutex> lk(g_mute_mu);
  for (int h : g_muted_handles) {
    if (h == handle)
      return;
  }
  if (g_muted_handles.size() < 16)
    g_muted_handles.push_back(handle);
}

bool should_mute_bgm() noexcept {
  return g_remote_playing.load(std::memory_order_acquire) ||
         g_focus_mode.load(std::memory_order_acquire);
}

void mute_handle(int handle) {
  const bool is_new = [&]() {
    std::lock_guard<std::mutex> lk(g_mute_mu);
    for (int h : g_muted_handles) {
      if (h == handle)
        return false;
    }
    if (g_muted_handles.size() < 16)
      g_muted_handles.push_back(handle);
    return true;
  }();
  if (is_new)
    LOG_INFO("[ps4_audio] muting BGM handle=%d (0xff)", handle);
  int zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  if (g_orig_set_vol)
    (void)g_orig_set_vol(handle, 0xff, zero);
  else if (g_api.set_vol)
    (void)g_api.set_vol(handle, 0xff, zero);
}

int audio_set_vol_hook(int handle, int flag, int *vol) {
  if (should_mute_bgm() &&
      handle != g_active_port.load(std::memory_order_acquire)) {
    track_muted_handle(handle);
    int zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    if (g_orig_set_vol)
      return g_orig_set_vol(handle, flag, zero);
    return g_api.set_vol ? g_api.set_vol(handle, flag, zero) : 0;
  }
  if (g_orig_set_vol)
    return g_orig_set_vol(handle, flag, vol);
  return g_api.set_vol ? g_api.set_vol(handle, flag, vol) : 0;
}

int audio_out_hook(int handle, const void *ptr) {
  if (should_mute_bgm() &&
      handle != g_active_port.load(std::memory_order_acquire)) {
    mute_handle(handle);
  }
  if (g_orig_audio_out)
    return g_orig_audio_out(handle, ptr);
  return g_api.output ? g_api.output(handle, ptr) : 0;
}

int audio_outputs_hook(SceAudioOutOutputParam *param, uint32_t num) {
  if (param && should_mute_bgm()) {
    const int active = g_active_port.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < num; ++i) {
      if (param[i].handle >= 0 && param[i].handle != active)
        mute_handle(param[i].handle);
    }
  }
  if (g_orig_audio_outs)
    return g_orig_audio_outs(param, num);
  return g_api.outputs ? g_api.outputs(param, num) : 0;
}

std::mutex g_ps4_install_mu;
std::atomic<int> g_ps4_client_fd{-1};

void install_bgm_mute_hook() {
  std::lock_guard<std::mutex> lk(g_ps4_install_mu);
  if (!ensure_api())
    return;
  if (!g_orig_set_vol && g_api.set_vol &&
      DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(g_api.set_vol),
                               reinterpret_cast<void *>(&audio_set_vol_hook),
                               &g_vol_detour)) {
    g_orig_set_vol = reinterpret_cast<AudioSetVolFn>(g_vol_detour.trampoline);
    LOG_INFO("[ps4_audio] hooked sceAudioOutSetVolume for 8-ch BGM mute");
  }
  if (!g_orig_audio_out && g_api.output &&
      DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(g_api.output),
                               reinterpret_cast<void *>(&audio_out_hook),
                               &g_audio_detour)) {
    g_orig_audio_out = reinterpret_cast<AudioOutFn>(g_audio_detour.trampoline);
    LOG_INFO("[ps4_audio] hooked sceAudioOutOutput for BGM ducking");
  }
  if (!g_orig_audio_outs && g_api.outputs &&
      DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(g_api.outputs),
                               reinterpret_cast<void *>(&audio_outputs_hook),
                               &g_audios_detour)) {
    g_orig_audio_outs =
        reinterpret_cast<AudioOutsFn>(g_audios_detour.trampoline);
    LOG_INFO("[ps4_audio] hooked sceAudioOutOutputs for BGM ducking");
  }
}

void restore_muted_bgm_handles() {
  g_remote_playing.store(false, std::memory_order_release);
  if (g_focus_mode.load(std::memory_order_acquire))
    return;
  std::vector<int> handles;
  {
    std::lock_guard<std::mutex> lk(g_mute_mu);
    handles.swap(g_muted_handles);
  }
  int full[8] = {32768, 32768, 32768, 32768, 32768, 32768, 32768, 32768};
  for (int h : handles) {
    if (g_orig_set_vol)
      (void)g_orig_set_vol(h, 0xff, full);
    else if (g_api.set_vol)
      (void)g_api.set_vol(h, 0xff, full);
  }
}

void apply_volume(int handle, int vol_0_100) {
  if (handle < 0)
    return;
  const int v = (std::clamp(vol_0_100, 0, 100) * 32768) / 100;
  int vol[8] = {v, v, v, v, v, v, v, v};
  if (g_orig_set_vol)
    (void)g_orig_set_vol(handle, 0xff, vol);
  else if (g_api.set_vol)
    (void)g_api.set_vol(handle, 0xff, vol);
}

int ensure_audio_port() {
  if (g_port_handle >= 0)
    return g_port_handle;
  if (!ensure_api())
    return -1;
  if (!g_inited && g_api.init) {
    (void)g_api.init();
    g_inited = true;
  }
  int32_t fg_user = 0xff;
  if (!g_api.get_fg_user || g_api.get_fg_user(&fg_user) != 0 || fg_user < 0)
    fg_user = 0xff;

  const struct {
    int uid;
    int type;
  } attempts[] = {
      {fg_user, 1}, // BGM (foreground user)
      {0xff, 1},    // BGM (everyone)
      {fg_user, 0}, // MAIN (foreground user fallback)
      {0xff, 0},    // MAIN (everyone fallback)
  };
  int fallback = -1;
  for (const auto &a : attempts) {
    const int h = g_api.open(a.uid, a.type, 0, kFrameSamples, kSampleRate, 1);
    if (h < 0)
      continue;
    apply_volume(h, g_volume);
    SceAudioOutPortState st{};
    const int src = g_api.get_state ? g_api.get_state(h, &st) : -1;
    const bool unmuted = (src == 0 && st.output != 0 && (st.flag & 1ULL) == 0);
    if (unmuted) {
      if (fallback >= 0 && g_api.close)
        (void)g_api.close(fallback);
      g_port_handle = h;
      g_active_port.store(h, std::memory_order_release);
      return h;
    }
    if (fallback < 0)
      fallback = h;
    else if (g_api.close)
      (void)g_api.close(h);
  }
  if (fallback >= 0) {
    g_port_handle = fallback;
    g_active_port.store(fallback, std::memory_order_release);
    return fallback;
  }
  return -1;
}

void close_audio_port() {
  restore_muted_bgm_handles();
  g_active_port.store(-1, std::memory_order_release);
  if (g_port_handle >= 0 && g_api.close) {
    (void)g_api.close(g_port_handle);
    g_port_handle = -1;
  }
}

bool recv_exact(int fd, void *dst, size_t len) {
  auto *p = static_cast<uint8_t *>(dst);
  size_t got = 0;
  while (got < len && g_running.load(std::memory_order_acquire)) {
    const ssize_t n = ::recv(fd, p + got, len - got, 0);
    if (n > 0) {
      got += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    return false;
  }
  return got == len;
}

void *audio_server_worker(void *) {
  const int srv = ::socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0)
    return nullptr;
  const int one = 1;
  (void)::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(kAudioPort);
  if (::bind(srv, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0 ||
      ::listen(srv, 2) != 0) {
    ::close(srv);
    return nullptr;
  }
  LOG_INFO("[ps4_audio] listening on 127.0.0.1:%u", kAudioPort);

  std::vector<uint8_t> buf(kFrameBytes);
  while (g_running.load(std::memory_order_acquire)) {
    struct pollfd pfd{srv, POLLIN, 0};
    if (::poll(&pfd, 1, 500) <= 0)
      continue;
    const int cfd = ::accept(srv, nullptr, nullptr);
    if (cfd < 0)
      continue;
    (void)::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    g_ps4_client_fd.store(cfd, std::memory_order_release);

    while (g_running.load(std::memory_order_acquire)) {
      PacketHeader hdr{};
      if (!recv_exact(cfd, &hdr, sizeof(hdr)) || hdr.magic != kMagic ||
          hdr.len > 65536) {
        break;
      }
      if (hdr.len > buf.size())
        buf.resize(hdr.len);
      if (hdr.len > 0 && !recv_exact(cfd, buf.data(), hdr.len))
        break;

      if (hdr.cmd == kCmdPcm && hdr.len == kFrameBytes) {
        install_bgm_mute_hook();
        g_remote_playing.store(true, std::memory_order_release);
        const int h = ensure_audio_port();
        if (h >= 0) {
          const int rc = g_orig_audio_out ? g_orig_audio_out(h, buf.data())
                                          : g_api.output(h, buf.data());
          if (rc < 0)
            close_audio_port();
        }
      } else if (hdr.cmd == kCmdVol && hdr.len == sizeof(int32_t)) {
        int32_t v = 85;
        std::memcpy(&v, buf.data(), sizeof(v));
        g_volume = std::clamp<int>(v, 0, 100);
        apply_volume(g_port_handle, g_volume);
      } else if (hdr.cmd == kCmdStop) {
        close_audio_port();
      } else if (hdr.cmd == kCmdBgmMute && hdr.len == sizeof(int32_t)) {
        int32_t m = 0;
        std::memcpy(&m, buf.data(), sizeof(m));
        set_focus_mode(m != 0);
      }
    }
    g_ps4_client_fd.store(-1, std::memory_order_release);
    ::close(cfd);
    close_audio_port();
  }

  close_audio_port();
  ::close(srv);
  return nullptr;
}

} // namespace

bool start() noexcept {
  if (g_running.exchange(true, std::memory_order_acq_rel))
    return true;
  if (pthread_create(&g_thread, nullptr, audio_server_worker, nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    return false;
  }
  g_thread_started = true;
  return true;
}

void set_focus_mode(bool active) noexcept {
  g_focus_mode.store(active, std::memory_order_release);
  if (active) {
    install_bgm_mute_hook();
  } else if (!g_remote_playing.load(std::memory_order_acquire)) {
    restore_muted_bgm_handles();
  }
}

bool is_focus_mode() noexcept {
  return g_focus_mode.load(std::memory_order_acquire);
}

bool is_remote_playing() noexcept {
  return g_remote_playing.load(std::memory_order_acquire);
}

void stop() noexcept {
  if (!g_running.exchange(false, std::memory_order_acq_rel))
    return;
  const int cfd = g_ps4_client_fd.load(std::memory_order_acquire);
  if (cfd >= 0)
    (void)::shutdown(cfd, SHUT_RDWR);
  if (g_thread_started) {
    (void)pthread_join(g_thread, nullptr);
    g_thread_started = false;
  }
}

} // namespace max::shellui::ps4::audio
