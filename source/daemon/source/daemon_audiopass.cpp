#include "daemon_audiopass.hpp"

#include <max/log.h>
#include <mutex>

#if !defined(PS4) && !defined(MAX_HOST_TEST)
extern "C" {
int sceKernelLoadStartModule(const char *path, size_t args, const void *argp,
                             uint32_t flags, const void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);
}
#endif

namespace max::daemon::audiopass {
namespace {

std::mutex g_mu;
int g_mode = 0xFF;
std::string g_last_error;

const char *mode_label(int mode) {
  switch (mode) {
  case 0: return "AC-3 (Dolby Digital)";
  case 1: return "AAC / ADTS";
  case 2: return "DTS";
  case 3: return "E-AC-3 (Dolby Digital Plus)";
  case 4: return "DTS-HD Type IV";
  case 5: return "LPCM 2ch / TrueHD MAT";
  case 6: return "LPCM 5.1";
  case 10: return "DD+ / JOC Atmos";
  case 0xFF: return "Stock Auto (0xFF)";
  default: return "Custom";
  }
}

bool is_valid_mode(int mode) {
  return mode == 0 || mode == 1 || mode == 2 || mode == 3 || mode == 4 ||
         mode == 5 || mode == 6 || mode == 10 || mode == 0xFF;
}

} // namespace

bool set_mode(int mode, std::string *err_out) {
  if (!is_valid_mode(mode)) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_last_error = "Unsupported HDMI passthrough mode";
    if (err_out) *err_out = g_last_error;
    return false;
  }

#if defined(PS4)
  std::lock_guard<std::mutex> lk(g_mu);
  g_last_error = "HDMI Ex passthrough is PS5-only";
  if (err_out) *err_out = g_last_error;
  return false;
#elif defined(MAX_HOST_TEST)
  std::lock_guard<std::mutex> lk(g_mu);
  g_mode = mode;
  g_last_error.clear();
  (void)err_out;
  return true;
#else
  int mod = sceKernelLoadStartModule("/system/common/lib/libSceAudioOut.sprx",
                                     0, nullptr, 0, nullptr, nullptr);
  if (mod < 0) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_last_error = "Failed to load libSceAudioOut.sprx";
    if (err_out) *err_out = g_last_error;
    return false;
  }
  using FnExOpen = int (*)(uint32_t, int);
  using FnExCfg = int (*)(int, uint32_t, int, int, int);
  FnExOpen fn_open = nullptr;
  FnExCfg fn_cfg = nullptr;
  sceKernelDlsym(mod, "sceAudioOutExOpen", reinterpret_cast<void **>(&fn_open));
  sceKernelDlsym(mod, "sceAudioOutExConfigureOutput",
                 reinterpret_cast<void **>(&fn_cfg));
  if (!fn_open || !fn_cfg) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_last_error = "sceAudioOutExOpen/ConfigureOutput not found";
    if (err_out) *err_out = g_last_error;
    return false;
  }
  // Mandatory order: sceAudioOutExOpen(0xFF, mode) first, then ConfigureOutput.
  int rc1 = fn_open(0xFFu, mode);
  int rc2 = fn_cfg(0, 0, mode, 1 /*HDMI*/, 0);
  if (rc1 < 0 && rc2 < 0) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_last_error = "AudioOutEx configuration failed";
    if (err_out) *err_out = g_last_error;
    return false;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  g_mode = mode;
  g_last_error.clear();
  LOG_INFO("[audiopass] Set HDMI passthrough mode %d (%s)", mode,
           mode_label(mode));
  return true;
#endif
}

void reset_on_exit() {
  if (g_mode != 0xFF) {
    std::string ignored;
    (void)set_mode(0xFF, &ignored);
  }
}

AudioPassStatus status() {
  std::lock_guard<std::mutex> lk(g_mu);
  AudioPassStatus s;
#if defined(PS4)
  s.supported = false;
#else
  s.supported = true;
#endif
  s.active_mode = g_mode;
  s.active_label = mode_label(g_mode);
  s.last_error = g_last_error;
  return s;
}

} // namespace max::daemon::audiopass
