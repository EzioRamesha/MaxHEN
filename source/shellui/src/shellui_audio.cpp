#include "shellui_audio.hpp"

#include <max/log.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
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

namespace max::shellui::audio {
namespace {

constexpr uint16_t kAudioPort = 9081;
constexpr uint32_t kMagic = 0x4D584155u; // "MXAU"
constexpr uint32_t kCmdPcm = 1;
constexpr uint32_t kCmdVol = 2;
constexpr uint32_t kCmdStop = 3;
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

std::atomic<bool> g_running{false};
pthread_t g_thread{};
bool g_thread_started = false;
int g_port_handle = -1;
int g_volume = 85;
bool g_inited = false;

void apply_volume(int handle, int vol_0_100) {
  if (handle < 0)
    return;
  const int v = (std::clamp(vol_0_100, 0, 100) * 32768) / 100;
  int vol[8] = {v, v, v, v, v, v, v, v};
  (void)sceAudioOutSetVolume(handle, 0x3, vol);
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
      return h;
    }
    if (fallback < 0)
      fallback = h;
    else
      (void)sceAudioOutClose(h);
  }
  if (fallback >= 0) {
    g_port_handle = fallback;
    return fallback;
  }
  return -1;
}

void close_audio_port() {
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
        const int h = ensure_audio_port();
        if (h >= 0) {
          if (sceAudioOutOutput(h, buf.data()) < 0)
            close_audio_port();
        }
      } else if (hdr.cmd == kCmdVol && hdr.len == sizeof(int32_t)) {
        int32_t v = 85;
        std::memcpy(&v, buf.data(), sizeof(v));
        g_volume = std::clamp<int>(v, 0, 100);
        apply_volume(g_port_handle, g_volume);
      } else if (hdr.cmd == kCmdStop) {
        close_audio_port();
      }
    }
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

void stop() noexcept {
  if (!g_running.exchange(false, std::memory_order_acq_rel))
    return;
  if (g_thread_started) {
    (void)pthread_join(g_thread, nullptr);
    g_thread_started = false;
  }
}

} // namespace max::shellui::audio
