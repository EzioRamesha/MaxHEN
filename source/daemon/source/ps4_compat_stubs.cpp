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

} // extern "C"
