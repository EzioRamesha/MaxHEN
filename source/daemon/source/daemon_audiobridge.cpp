#include "daemon_audiobridge.hpp"

#include "max_thread.hpp"
#include <max/log.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#if !defined(PS4) && !defined(MAX_HOST_TEST)
extern "C" {
int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                             uint32_t flags, const void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);
}
#endif

namespace max::daemon::audiobridge {
namespace {

constexpr size_t kRingBytes = 256 * 1024; // ~1.36s @ 48kHz 16-bit stereo
std::mutex g_mu;
std::atomic<bool> g_running{false};
std::atomic<int> g_gain_pct{100};
std::atomic<int> g_clients{0};
std::atomic<uint64_t> g_frames{0};
std::atomic<uint32_t> g_reopens{0};
std::string g_last_error;
pthread_t g_worker{};
bool g_joinable = false;

std::vector<uint8_t> g_ring(kRingBytes, 0);
uint64_t g_write_seq = 0;

#if !defined(PS4) && !defined(MAX_HOST_TEST)
void push_pcm_bytes(const uint8_t *data, size_t len) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (size_t i = 0; i < len; i++) {
    g_ring[(g_write_seq + i) % kRingBytes] = data[i];
  }
  g_write_seq += len;
}

using FnInit = int (*)(void *);
using FnTerm = int (*)(void);
using FnOpenAudio = int (*)(const uint8_t *param, uint64_t *handle_out);
using FnClose = int (*)(uint64_t handle);
using FnStart = int (*)(uint64_t handle);
using FnStop = int (*)(uint64_t handle);
using FnReadAudio = int (*)(uint64_t handle, void *buf, uint32_t buf_size,
                            uint32_t *read_size_out);

void *capture_worker(void *arg) {
  (void)arg;
  // Mandatory load order: libSceIpmi.sprx BEFORE libSceAvcap2.sprx.
  int ipmi_mod = sceKernelLoadStartModule("/system/common/lib/libSceIpmi.sprx", 0,
                                          nullptr, 0, nullptr, nullptr);
  (void)ipmi_mod;
  int av_mod = sceKernelLoadStartModule("/system/common/lib/libSceAvcap2.sprx",
                                        0, nullptr, 0, nullptr, nullptr);
  if (av_mod < 0) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_last_error = "Failed to load libSceAvcap2.sprx";
    g_running.store(false, std::memory_order_release);
    return nullptr;
  }

  FnInit fn_init = nullptr;
  FnTerm fn_term = nullptr;
  FnOpenAudio fn_open = nullptr;
  FnClose fn_close = nullptr;
  FnStart fn_start = nullptr;
  FnStop fn_stop = nullptr;
  FnReadAudio fn_read = nullptr;

  sceKernelDlsym(av_mod, "sceAvcap2Initialize", reinterpret_cast<void **>(&fn_init));
  sceKernelDlsym(av_mod, "sceAvcap2Terminate", reinterpret_cast<void **>(&fn_term));
  sceKernelDlsym(av_mod, "sceAvcap2OpenAudio", reinterpret_cast<void **>(&fn_open));
  sceKernelDlsym(av_mod, "sceAvcap2Close", reinterpret_cast<void **>(&fn_close));
  sceKernelDlsym(av_mod, "sceAvcap2Start", reinterpret_cast<void **>(&fn_start));
  sceKernelDlsym(av_mod, "sceAvcap2Stop", reinterpret_cast<void **>(&fn_stop));
  sceKernelDlsym(av_mod, "sceAvcap2ReadAudio", reinterpret_cast<void **>(&fn_read));

  if (!fn_open || !fn_start || !fn_read || !fn_close || !fn_stop) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_last_error = "Missing sceAvcap2 audio symbols";
    g_running.store(false, std::memory_order_release);
    return nullptr;
  }

  if (fn_init) {
    uint8_t init_param[64]{};
    (void)fn_init(init_param);
  }

  std::vector<float> fbuf(4096 * 2, 0.0f);
  std::vector<int16_t> ibuf(4096 * 2, 0);

  while (g_running.load(std::memory_order_acquire)) {
    uint8_t open_param[0x38]{};
    open_param[0] = 0x38;
    open_param[4] = 2; // Remote Play mix (game + system)
    open_param[8] = 0; // 48 kHz float32 stereo

    uint64_t handle = 0;
    int rc = fn_open(open_param, &handle);
    if (rc < 0 || handle == 0) {
      std::lock_guard<std::mutex> lk(g_mu);
      g_last_error = "sceAvcap2OpenAudio busy or failed";
      ::usleep(250000);
      continue;
    }
    if (fn_start(handle) < 0) {
      fn_close(handle);
      ::usleep(250000);
      continue;
    }

    while (g_running.load(std::memory_order_acquire)) {
      uint32_t read_bytes = 0;
      uint32_t r = static_cast<uint32_t>(
          fn_read(handle, fbuf.data(),
                  static_cast<uint32_t>(fbuf.size() * sizeof(float)),
                  &read_bytes));
      if (r == 0x81950002u) { // empty
        ::usleep(5000);
        continue;
      }
      if (r == 0x81950008u) { // session closed on game exit
        g_reopens.fetch_add(1, std::memory_order_relaxed);
        break;
      }
      if (r == 0x81950004u) { // overrun
        continue;
      }
      if (static_cast<int32_t>(r) < 0) {
        break;
      }
      const size_t samples = read_bytes / sizeof(float);
      const float gain = static_cast<float>(g_gain_pct.load(std::memory_order_relaxed)) / 100.0f;
      for (size_t i = 0; i < samples; i++) {
        float v = fbuf[i] * gain * 32767.0f;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        ibuf[i] = static_cast<int16_t>(v);
      }
      push_pcm_bytes(reinterpret_cast<const uint8_t *>(ibuf.data()),
                     samples * sizeof(int16_t));
      g_frames.fetch_add(samples / 2, std::memory_order_relaxed);
    }

    (void)fn_stop(handle);
    (void)fn_close(handle);
  }

  if (fn_term) {
    (void)fn_term();
  }
  return nullptr;
}
#endif

} // namespace

bool start(std::string *err_out) {
#if defined(PS4)
  std::lock_guard<std::mutex> lk(g_mu);
  g_last_error = "Avcap2 audio bridge is PS5-only";
  if (err_out) *err_out = g_last_error;
  return false;
#elif defined(MAX_HOST_TEST)
  std::lock_guard<std::mutex> lk(g_mu);
  g_last_error.clear();
  g_running.store(true, std::memory_order_release);
  (void)err_out;
  return true;
#else
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_running.load(std::memory_order_acquire)) {
    return true;
  }
  g_last_error.clear();
  g_running.store(true, std::memory_order_release);
  if (max::daemon::pthread_create_with_stack(&g_worker, capture_worker,
                                             nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    g_last_error = "Failed to spawn audio bridge thread";
    if (err_out) *err_out = g_last_error;
    return false;
  }
  g_joinable = true;
  return true;
#endif
}

void stop() {
  pthread_t th{};
  bool join = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_running.store(false, std::memory_order_release);
    if (g_joinable) {
      th = g_worker;
      g_joinable = false;
      join = true;
    }
  }
  if (join) {
    ::pthread_join(th, nullptr);
  }
}

void set_gain(int gain_pct) {
  g_gain_pct.store(std::clamp(gain_pct, 0, 200), std::memory_order_relaxed);
}

AudioBridgeStatus status() {
  std::lock_guard<std::mutex> lk(g_mu);
  AudioBridgeStatus s;
#if defined(PS4)
  s.supported = false;
#else
  s.supported = true;
#endif
  s.running = g_running.load(std::memory_order_acquire);
  s.gain_pct = g_gain_pct.load(std::memory_order_relaxed);
  s.active_clients = g_clients.load(std::memory_order_relaxed);
  s.frames_captured = g_frames.load(std::memory_order_relaxed);
  s.session_reopens = g_reopens.load(std::memory_order_relaxed);
  s.last_error = g_last_error;
  return s;
}

void handle_http_stream(int fd) {
  if (!g_running.load(std::memory_order_acquire)) {
    std::string ignored;
    (void)start(&ignored);
  }
  g_clients.fetch_add(1, std::memory_order_relaxed);

  const char hdr[] =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: audio/wav\r\n"
      "Cache-Control: no-store, no-cache\r\n"
      "Connection: close\r\n\r\n";
  if (::send(fd, hdr, sizeof(hdr) - 1, 0) <= 0) {
    g_clients.fetch_sub(1, std::memory_order_relaxed);
    return;
  }

  // 44-byte streaming WAV header: 48 kHz, 2 ch, 16-bit PCM
  const uint8_t wav_hdr[44] = {
      'R','I','F','F', 0xff,0xff,0xff,0xff, 'W','A','V','E',
      'f','m','t',' ', 16,0,0,0, 1,0, 2,0,
      0x80,0xbb,0x00,0x00, // 48000 Hz
      0x00,0xee,0x02,0x00, // 192000 B/s
      4,0, 16,0,
      'd','a','t','a', 0xff,0xff,0xff,0xff
  };
  if (::send(fd, wav_hdr, sizeof(wav_hdr), 0) <= 0) {
    g_clients.fetch_sub(1, std::memory_order_relaxed);
    return;
  }

  uint64_t read_seq = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    read_seq = g_write_seq;
  }

  std::vector<uint8_t> chunk(16384);
  while (g_running.load(std::memory_order_acquire)) {
    size_t avail = 0;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_write_seq > read_seq) {
        if (g_write_seq - read_seq > kRingBytes) {
          read_seq = g_write_seq - kRingBytes;
        }
        avail = std::min<size_t>(chunk.size(),
                                 static_cast<size_t>(g_write_seq - read_seq));
        for (size_t i = 0; i < avail; i++) {
          chunk[i] = g_ring[(read_seq + i) % kRingBytes];
        }
        read_seq += avail;
      }
    }
    if (avail == 0) {
      ::usleep(10000);
      continue;
    }
    size_t sent = 0;
    bool err = false;
    while (sent < avail) {
      ssize_t n = ::send(fd, chunk.data() + sent, avail - sent, 0);
      if (n <= 0) {
        err = true;
        break;
      }
      sent += static_cast<size_t>(n);
    }
    if (err) {
      break;
    }
  }
  g_clients.fetch_sub(1, std::memory_order_relaxed);
}

} // namespace max::daemon::audiobridge
