/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) compatibility shims for PS5-only system symbols referenced by
 * the shared daemon codebase.
 */

#include <max/kernel_sdk.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <elf.h>
#include <signal.h>
#include <sys/types.h>

extern "C" int sceKernelLoadStartModule(const char *, size_t, const void *,
                                        uint32_t, void *, int *);

namespace {
int g_audio_mod = -1;
int ensure_audio_mod() {
  if (g_audio_mod >= 0)
    return g_audio_mod;
  g_audio_mod = sceKernelLoadStartModule(
      "/system/common/lib/libSceAudioOut.sprx", 0, nullptr, 0, nullptr, nullptr);
  return g_audio_mod;
}
template <typename Fn> Fn resolve_audio(const char *sym) {
  const int mod = ensure_audio_mod();
  if (mod < 0)
    return nullptr;
  return reinterpret_cast<Fn>(
      kernel_dynlib_dlsym(-1, static_cast<uint32_t>(mod), sym));
}
} // namespace

extern "C" {

typedef struct {
  uint64_t pad0;
  char version_str[0x1C];
  uint32_t version;
  uint64_t pad1;
} OrbisSwVerShim;

int sceKernelGetProsperoSystemSwVersion(OrbisSwVerShim *ver) {
  if (!ver)
    return -1;
  std::memset(ver, 0, sizeof(*ver));
  const uint32_t raw = kernel_get_fw_version();
  ver->version = raw;
  const unsigned major = (raw >> 24) & 0xFFu;
  const unsigned minor = (raw >> 16) & 0xFFu;
  std::snprintf(ver->version_str, sizeof(ver->version_str), "%02u.%02u", major,
                minor);
  return 0;
}

int sceKernelTerminateProcess(int pid) {
  return (pid > 1) ? kill(static_cast<pid_t>(pid), SIGKILL) : -1;
}

int sceNotificationSend(int, bool, const char *) { return 0; }

int sceLncUtilLaunchApp(const char *, const char *const *, void *) {
  return -1;
}

int sceAudioOutAttachToApplicationByPid(int) { return 0; }
int sceAudioOutDetachFromApplicationByPid(int) { return 0; }

int sceAudioOutInit(void) {
  static auto fn = resolve_audio<int (*)(void)>("sceAudioOutInit");
  return fn ? fn() : -1;
}
int sceAudioOutOpen(int uid, int type, int index, uint32_t len, uint32_t freq,
                    uint32_t param) {
  static auto fn =
      resolve_audio<int (*)(int, int, int, uint32_t, uint32_t, uint32_t)>(
          "sceAudioOutOpen");
  return fn ? fn(uid, type, index, len, freq, param) : -1;
}
int sceAudioOutOutput(int handle, const void *ptr) {
  static auto fn =
      resolve_audio<int (*)(int, const void *)>("sceAudioOutOutput");
  return fn ? fn(handle, ptr) : -1;
}
int sceAudioOutSetVolume(int handle, int flag, int *vol) {
  static auto fn =
      resolve_audio<int (*)(int, int, int *)>("sceAudioOutSetVolume");
  return fn ? fn(handle, flag, vol) : -1;
}
int sceAudioOutGetPortState(int handle, void *state) {
  static auto fn =
      resolve_audio<int (*)(int, void *)>("sceAudioOutGetPortState");
  return fn ? fn(handle, state) : -1;
}
int sceAudioOutClose(int handle) {
  static auto fn = resolve_audio<int (*)(int)>("sceAudioOutClose");
  return fn ? fn(handle) : -1;
}

int _sceApplicationGetAppId(int, uint32_t *app_id) {
  if (app_id)
    *app_id = 0;
  return -1;
}

int elfldr_sanity_check(uint8_t *elf, size_t size) {
  if (!elf || size < sizeof(Elf64_Ehdr))
    return -1;
  return (std::memcmp(elf, ELFMAG, SELFMAG) == 0 && elf[EI_CLASS] == ELFCLASS64)
             ? 0
             : -1;
}

int elfldr_spawn(const char *, int, uint8_t *, size_t) { return -1; }

int sceSystemServiceGetAppIdOfRunningBigApp(void) {
  static auto fn = []() -> int (*)(void) {
    const int mod = sceKernelLoadStartModule(
        "/system/common/lib/libSceSystemService.sprx", 0, nullptr, 0, nullptr,
        nullptr);
    if (mod < 0)
      return nullptr;
    return reinterpret_cast<int (*)(void)>(kernel_dynlib_dlsym(
        -1, static_cast<uint32_t>(mod),
        "sceSystemServiceGetAppIdOfRunningBigApp"));
  }();
  return fn ? fn() : -1;
}

int posix_fadvise(int, off_t, off_t, int) { return 0; }
int posix_fallocate(int, off_t, off_t) { return 0; }

} // extern "C"
