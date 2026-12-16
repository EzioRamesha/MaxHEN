#include "shellui_audio.hpp"

#include <max/detour.h>
#include <max/log.h>
#include <max/proc.h>
#include <ps5/kernel.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cmath>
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

extern "C" {
int sceAudioOutInit(void);
int sceAudioOutOpen(int userId, int type, int index, uint32_t len,
                    uint32_t freq, uint32_t param);
int sceAudioOutOutput(int handle, const void *ptr);
struct SceAudioOutOutputParam {
  int32_t handle;
  const void *ptr;
};
int sceAudioOutOutputs(SceAudioOutOutputParam *param, uint32_t num);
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
int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                             uint32_t flags, void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);
}

namespace max::shellui::audio {
namespace {

constexpr uint16_t kAudioPort = 9081;
constexpr uint32_t kMagic = 0x4D584155u; // "MXAU"
constexpr uint32_t kCmdPcm = 1;
constexpr uint32_t kCmdVol = 2;
constexpr uint32_t kCmdStop = 3;
constexpr uint32_t kCmdBgmMute = 4;
constexpr uint32_t kCmdMeta = 5;
constexpr uint32_t kFrameSamples = 1024;
constexpr uint32_t kSampleRate = 48000;
constexpr size_t kFrameBytes = kFrameSamples * 4;

#pragma pack(push, 1)
struct PacketHeader {
  uint32_t magic;
  uint32_t cmd;
  uint32_t len;
};
struct MetaPayload {
  uint64_t elapsed_ms;
  uint64_t duration_ms;
  uint8_t playing;
  uint8_t paused;
  uint8_t volume;
  uint8_t reserved;
};
#pragma pack(pop)

// Lock-free seqlock for 60fps UI3 spectrum & progress readout
std::atomic<uint64_t> g_vis_seq{0};
AudioVisSnapshot g_vis_data{};

void publish_vis_bands(const float (&bands)[kSpectrumBands], bool playing) {
  const uint64_t s = g_vis_seq.load(std::memory_order_relaxed);
  g_vis_seq.store(s + 1, std::memory_order_release); // odd = writing
  for (int i = 0; i < kSpectrumBands; ++i)
    g_vis_data.bands[i] = bands[i];
  g_vis_data.playing = playing;
  g_vis_data.seq = (s + 2) >> 1;
  g_vis_seq.store(s + 2, std::memory_order_release); // even = stable
}

void publish_vis_meta(const MetaPayload &m) {
  const uint64_t s = g_vis_seq.load(std::memory_order_relaxed);
  g_vis_seq.store(s + 1, std::memory_order_release);
  g_vis_data.elapsed_ms = m.elapsed_ms;
  g_vis_data.duration_ms = m.duration_ms;
  g_vis_data.playing = (m.playing != 0);
  g_vis_data.paused = (m.paused != 0);
  g_vis_data.volume = static_cast<int>(m.volume);
  g_vis_data.seq = (s + 2) >> 1;
  g_vis_seq.store(s + 2, std::memory_order_release);
}

void clear_vis_state() {
  const uint64_t s = g_vis_seq.load(std::memory_order_relaxed);
  g_vis_seq.store(s + 1, std::memory_order_release);
  for (int i = 0; i < kSpectrumBands; ++i)
    g_vis_data.bands[i] = 0.0f;
  g_vis_data.playing = false;
  g_vis_data.paused = false;
  g_vis_data.elapsed_ms = 0;
  g_vis_data.duration_ms = 0;
  g_vis_data.seq = (s + 2) >> 1;
  g_vis_seq.store(s + 2, std::memory_order_release);
}

void compute_pcm_spectrum(const uint8_t *pcm_bytes) {
  // In-place 256-point radix-2 FFT on mono mixdown (decimated 4:1 from 1024)
  constexpr int N = 256;
  constexpr float kPi = 3.14159265358979323846f;
  float re[N];
  float im[N];
  const auto *samples = reinterpret_cast<const int16_t *>(pcm_bytes);
  for (int i = 0; i < N; ++i) {
    const int idx = i * 4;
    const float mono =
        (static_cast<float>(samples[idx * 2]) +
         static_cast<float>(samples[idx * 2 + 1])) *
        (0.5f / 32768.0f);
    const float win = 0.5f * (1.0f - std::cos(2.0f * kPi * i / (N - 1)));
    re[i] = mono * win;
    im[i] = 0.0f;
  }

  // Bit-reversal permutation
  for (int i = 1, j = 0; i < N; ++i) {
    int bit = N >> 1;
    for (; j & bit; bit >>= 1)
      j ^= bit;
    j ^= bit;
    if (i < j) {
      std::swap(re[i], re[j]);
      std::swap(im[i], im[j]);
    }
  }

  // Butterfly stages
  for (int len = 2; len <= N; len <<= 1) {
    const float ang = -2.0f * kPi / static_cast<float>(len);
    const float wlen_r = std::cos(ang);
    const float wlen_i = std::sin(ang);
    for (int i = 0; i < N; i += len) {
      float wr = 1.0f, wi = 0.0f;
      const int half = len >> 1;
      for (int j = 0; j < half; ++j) {
        const float ur = re[i + j];
        const float ui = im[i + j];
        const float vr = re[i + j + half] * wr - im[i + j + half] * wi;
        const float vi = re[i + j + half] * wi + im[i + j + half] * wr;
        re[i + j] = ur + vr;
        im[i + j] = ui + vi;
        re[i + j + half] = ur - vr;
        im[i + j + half] = ui - vi;
        const float nwr = wr * wlen_r - wi * wlen_i;
        wi = wr * wlen_i + wi * wlen_r;
        wr = nwr;
      }
    }
  }

  // Fold 128 positive-frequency bins into 20 logarithmic bands with smooth envelope
  static float smoothed[kSpectrumBands]{};
  static constexpr int kBinEdges[kSpectrumBands + 1] = {
      1, 2, 3, 4, 5, 6, 8, 10, 12, 15, 19, 24, 30, 38, 48, 60, 75, 92, 110, 128};
  for (int b = 0; b < kSpectrumBands; ++b) {
    const int lo = kBinEdges[b];
    const int hi = std::max(lo + 1, kBinEdges[b + 1]);
    float sum = 0.0f;
    for (int k = lo; k < hi && k < N / 2; ++k) {
      sum += std::sqrt(re[k] * re[k] + im[k] * im[k]);
    }
    const float avg = sum / static_cast<float>(hi - lo);
    // Log-compressed perceptual level in [0..1]
    const float norm =
        std::clamp(std::log1pf(avg * 3.8f) / std::log1pf(24.0f), 0.0f, 1.0f);
    if (norm > smoothed[b])
      smoothed[b] = smoothed[b] * 0.40f + norm * 0.60f; // crisp attack
    else
      smoothed[b] = smoothed[b] * 0.80f + norm * 0.20f; // smooth decay
  }
  publish_vis_bands(smoothed, true);
}

std::atomic<bool> g_running{false};
std::atomic<bool> g_remote_playing{false};
std::atomic<bool> g_focus_mode{false};
std::atomic<bool> g_bgm_mute_lock{false};
std::atomic<int> g_active_port{-1};
std::atomic<int> g_client_fd{-1};
pthread_t g_thread{};
bool g_thread_started = false;
int g_port_handle = -1;
std::atomic<int> g_volume{85};
bool g_inited = false;
std::mutex g_install_mu;

using AudioOutFn = int (*)(int handle, const void *ptr);
using AudioOutsFn = int (*)(SceAudioOutOutputParam *param, uint32_t num);
using AudioSetVolFn = int (*)(int handle, int flag, int *vol);
DetourHandle g_audio_detour{};
DetourHandle g_audios_detour{};
DetourHandle g_vol_detour{};
AudioOutFn g_orig_audio_out = nullptr;
AudioOutsFn g_orig_audio_outs = nullptr;
AudioSetVolFn g_orig_set_vol = nullptr;
std::mutex g_mute_mu;
std::vector<int> g_muted_handles;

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
         g_focus_mode.load(std::memory_order_acquire) ||
         g_bgm_mute_lock.load(std::memory_order_acquire);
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
    LOG_INFO("[shellui_audio] muting handle=%d (0xff)", handle);
  int zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  if (g_orig_set_vol)
    (void)g_orig_set_vol(handle, 0xff, zero);
  else
    (void)sceAudioOutSetVolume(handle, 0xff, zero);
}

int audio_set_vol_hook(int handle, int flag, int *vol) {
  if (should_mute_bgm() &&
      handle != g_active_port.load(std::memory_order_acquire)) {
    track_muted_handle(handle);
    int zero[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    return g_orig_set_vol ? g_orig_set_vol(handle, flag, zero)
                          : sceAudioOutSetVolume(handle, flag, zero);
  }
  return g_orig_set_vol ? g_orig_set_vol(handle, flag, vol)
                        : sceAudioOutSetVolume(handle, flag, vol);
}

int audio_out_hook(int handle, const void *ptr) {
  if (should_mute_bgm() &&
      handle != g_active_port.load(std::memory_order_acquire)) {
    mute_handle(handle);
  }
  return g_orig_audio_out ? g_orig_audio_out(handle, ptr)
                          : sceAudioOutOutput(handle, ptr);
}

int audio_outputs_hook(SceAudioOutOutputParam *param, uint32_t num) {
  if (param && should_mute_bgm()) {
    const int active = g_active_port.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < num; ++i) {
      if (param[i].handle >= 0 && param[i].handle != active)
        mute_handle(param[i].handle);
    }
  }
  return g_orig_audio_outs ? g_orig_audio_outs(param, num)
                           : sceAudioOutOutputs(param, num);
}

void install_bgm_mute_hook() {
  std::lock_guard<std::mutex> lk(g_install_mu);
  if (g_orig_audio_out && g_orig_audio_outs && g_orig_set_vol)
    return;
  int mod = get_module_handle(getpid(), "libSceAudioOut.sprx");
  if (mod < 0) {
    mod = sceKernelLoadStartModule("/system/common/lib/libSceAudioOut.sprx", 0,
                                   nullptr, 0, nullptr, nullptr);
  }
  if (mod < 0) {
    LOG_ERROR("[shellui_audio] libSceAudioOut.sprx not found (mod=0x%x)", mod);
    return;
  }
  if (!g_orig_set_vol) {
    void *vaddr = reinterpret_cast<void *>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(mod), "sceAudioOutSetVolume"));
    if (vaddr &&
        DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(vaddr),
                                 reinterpret_cast<void *>(&audio_set_vol_hook),
                                 &g_vol_detour)) {
      g_orig_set_vol = reinterpret_cast<AudioSetVolFn>(g_vol_detour.trampoline);
      LOG_INFO("[shellui_audio] hooked sceAudioOutSetVolume for BGM lock");
    } else {
      LOG_WARN("[shellui_audio] hook sceAudioOutSetVolume failed addr=%p",
               vaddr);
    }
  }
  if (!g_orig_audio_out) {
    void *addr = reinterpret_cast<void *>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(mod), "sceAudioOutOutput"));
    if (addr &&
        DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(addr),
                                 reinterpret_cast<void *>(&audio_out_hook),
                                 &g_audio_detour)) {
      g_orig_audio_out = reinterpret_cast<AudioOutFn>(g_audio_detour.trampoline);
      LOG_INFO("[shellui_audio] hooked sceAudioOutOutput for Home BGM ducking");
    } else {
      LOG_WARN("[shellui_audio] hook sceAudioOutOutput failed addr=%p", addr);
    }
  }
  if (!g_orig_audio_outs) {
    void *saddr = reinterpret_cast<void *>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(mod), "sceAudioOutOutputs"));
    if (saddr &&
        DetourFunctionWithHandle(reinterpret_cast<uintptr_t>(saddr),
                                 reinterpret_cast<void *>(&audio_outputs_hook),
                                 &g_audios_detour)) {
      g_orig_audio_outs =
          reinterpret_cast<AudioOutsFn>(g_audios_detour.trampoline);
      LOG_INFO("[shellui_audio] hooked sceAudioOutOutputs for Home BGM ducking");
    } else {
      LOG_WARN("[shellui_audio] hook sceAudioOutOutputs failed addr=%p", saddr);
    }
  }
}

void restore_muted_bgm_handles() {
  g_remote_playing.store(false, std::memory_order_release);
  if (g_focus_mode.load(std::memory_order_acquire) ||
      g_bgm_mute_lock.load(std::memory_order_acquire))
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
    else
      (void)sceAudioOutSetVolume(h, 0xff, full);
  }
}

void apply_volume(int handle, int vol_0_100) {
  if (handle < 0)
    return;
  const int v = (std::clamp(vol_0_100, 0, 100) * 32768) / 100;
  int vol[8] = {v, v, v, v, v, v, v, v};
  if (g_orig_set_vol)
    (void)g_orig_set_vol(handle, 0xff, vol);
  else
    (void)sceAudioOutSetVolume(handle, 0xff, vol);
}

int ensure_audio_port() {
  if (g_port_handle >= 0)
    return g_port_handle;
  if (!g_inited) {
    (void)sceAudioOutInit();
    g_inited = true;
  }
  int32_t fg_user = 0xff;
  if (sceUserServiceGetForegroundUser(&fg_user) != 0 || fg_user < 0)
    fg_user = 0xff;

  const struct {
    int uid;
    int type;
  } attempts[] = {
      {fg_user, 1}, // BGM (foreground user — mutes default PS5 Home BGM)
      {0xff, 1},    // BGM (everyone)
      {fg_user, 0}, // MAIN (foreground user fallback)
      {0xff, 0},    // MAIN (everyone fallback)
  };
  int fallback = -1;
  for (const auto &a : attempts) {
    const int h =
        sceAudioOutOpen(a.uid, a.type, 0, kFrameSamples, kSampleRate, 1);
    if (h < 0)
      continue;
    apply_volume(h, g_volume);
    SceAudioOutPortState st{};
    const int src = sceAudioOutGetPortState(h, &st);
    const bool unmuted = (src == 0 && st.output != 0 && (st.flag & 1ULL) == 0);
    LOG_INFO("[shellui_audio] cand h=%d t=%d uid=0x%x out=%u flag=0x%llx", h,
             a.type, static_cast<unsigned>(a.uid),
             static_cast<unsigned>(st.output),
             static_cast<unsigned long long>(st.flag));
    if (unmuted) {
      if (fallback >= 0)
        (void)sceAudioOutClose(fallback);
      g_port_handle = h;
      g_active_port.store(h, std::memory_order_release);
      return h;
    }
    if (fallback < 0)
      fallback = h;
    else
      (void)sceAudioOutClose(h);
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
  if (g_port_handle >= 0) {
    (void)sceAudioOutClose(g_port_handle);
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
  LOG_INFO("[shellui_audio] listening on 127.0.0.1:%u", kAudioPort);

  std::vector<uint8_t> buf(kFrameBytes);
  while (g_running.load(std::memory_order_acquire)) {
    struct pollfd pfd{srv, POLLIN, 0};
    if (::poll(&pfd, 1, 500) <= 0)
      continue;
    const int cfd = ::accept(srv, nullptr, nullptr);
    if (cfd < 0)
      continue;
    (void)::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    g_client_fd.store(cfd, std::memory_order_release);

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
        compute_pcm_spectrum(buf.data());
        const int h = ensure_audio_port();
        if (h >= 0) {
          const int rc = g_orig_audio_out ? g_orig_audio_out(h, buf.data())
                                          : sceAudioOutOutput(h, buf.data());
          if (rc < 0)
            close_audio_port();
        }
      } else if (hdr.cmd == kCmdMeta && hdr.len == sizeof(MetaPayload)) {
        MetaPayload mp{};
        std::memcpy(&mp, buf.data(), sizeof(mp));
        publish_vis_meta(mp);
      } else if (hdr.cmd == kCmdVol && hdr.len == sizeof(int32_t)) {
        int32_t v = 85;
        std::memcpy(&v, buf.data(), sizeof(v));
        const int clamped = std::clamp<int>(v, 0, 100);
        g_volume.store(clamped, std::memory_order_release);
        apply_volume(g_port_handle, clamped);
      } else if (hdr.cmd == kCmdStop) {
        clear_vis_state();
        close_audio_port();
      } else if (hdr.cmd == kCmdBgmMute && hdr.len == sizeof(int32_t)) {
        int32_t m = 0;
        std::memcpy(&m, buf.data(), sizeof(m));
        set_bgm_mute_locked(m != 0);
      }
    }
    g_client_fd.store(-1, std::memory_order_release);
    ::close(cfd);
    clear_vis_state();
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
  } else if (!g_remote_playing.load(std::memory_order_acquire) &&
             !g_bgm_mute_lock.load(std::memory_order_acquire)) {
    restore_muted_bgm_handles();
  }
}

void set_bgm_mute_locked(bool locked) noexcept {
  g_bgm_mute_lock.store(locked, std::memory_order_release);
  if (locked) {
    install_bgm_mute_hook();
  } else if (!g_remote_playing.load(std::memory_order_acquire) &&
             !g_focus_mode.load(std::memory_order_acquire)) {
    restore_muted_bgm_handles();
  }
}

bool is_bgm_mute_locked() noexcept {
  return g_bgm_mute_lock.load(std::memory_order_acquire);
}

AudioVisSnapshot get_vis_snapshot() noexcept {
  AudioVisSnapshot out{};
  for (int tries = 0; tries < 4; ++tries) {
    const uint64_t s1 = g_vis_seq.load(std::memory_order_acquire);
    if (s1 & 1u)
      continue;
    out = g_vis_data;
    const uint64_t s2 = g_vis_seq.load(std::memory_order_acquire);
    if (s1 == s2)
      return out;
  }
  return out;
}

void stop() noexcept {
  if (!g_running.exchange(false, std::memory_order_acq_rel))
    return;
  const int cfd = g_client_fd.load(std::memory_order_acquire);
  if (cfd >= 0)
    (void)::shutdown(cfd, SHUT_RDWR);
  if (g_thread_started) {
    (void)pthread_join(g_thread, nullptr);
    g_thread_started = false;
  }
}

} // namespace max::shellui::audio
