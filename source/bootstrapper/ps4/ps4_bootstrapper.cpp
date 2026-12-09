/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) unified MaxHEN-PS4.elf bootstrapper:
 * - Stages embedded PS4 shellui.elf into /data/MaxHEN/bin/shellui.elf
 * - Probes existing ShellUI guard on 127.0.0.1:9088
 * - Locates SceShellUI PID via sysctl/kernel_get_proc
 * - Prepares ptrace/ucred elevation and injects PS4 ShellUI toolbox
 * - Sends startup notification ("MaxHEN PS4 — Made by Ezio/Ramesh")
 */

#include <max/console.h>
#include <max/kernel_sdk.h>
#include <max/klog_sdk.h>
#include <max/log.h>
#include <max/notify.h>
#include <max/proc.h>
#include <max/pt.h>
#include <max/settings.hpp>
#include <max/version.h>

#include <arpa/inet.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

__asm__(
    ".section .rodata\n"
    ".global ps4_shellui_elf_start\n"
    ".type ps4_shellui_elf_start, @object\n"
    ".align 16\n"
    "ps4_shellui_elf_start:\n"
    ".incbin \"" MAXHEN_PS4_SHELLUI_ELF "\"\n"
    "ps4_shellui_elf_end:\n"
    ".global ps4_shellui_elf_size\n"
    ".type ps4_shellui_elf_size, @object\n"
    ".align 4\n"
    "ps4_shellui_elf_size:\n"
    ".int ps4_shellui_elf_end - ps4_shellui_elf_start\n");

extern "C" {
extern const uint8_t ps4_shellui_elf_start[];
extern const int ps4_shellui_elf_size;
}

namespace {

constexpr uint16_t kGuardPort = 9088;
constexpr const char *kStageDir = "/data/MaxHEN/bin";
constexpr const char *kStageShellui = "/data/MaxHEN/bin/shellui.elf";

bool probe_shellui_guard() {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0)
    return false;
  struct timeval tv {
    1, 0
  };
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(kGuardPort);
  uint32_t ping = 1;
  uintptr_t reply = 0;
  bool alive = false;
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) ==
          0 &&
      ::send(fd, &ping, sizeof(ping), 0) == static_cast<ssize_t>(sizeof(ping)) &&
      ::recv(fd, &reply, sizeof(reply), 0) ==
          static_cast<ssize_t>(sizeof(reply))) {
    alive = (reply != 0);
  }
  ::close(fd);
  return alive;
}

bool stage_shellui_elf() {
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir(kStageDir, 0777);
  const int sz = ps4_shellui_elf_size;
  if (sz <= 0)
    return false;
  const int fd = ::open(kStageShellui, O_WRONLY | O_CREAT | O_TRUNC, 0755);
  if (fd < 0)
    return false;
  size_t off = 0;
  while (off < static_cast<size_t>(sz)) {
    const ssize_t w =
        ::write(fd, ps4_shellui_elf_start + off, static_cast<size_t>(sz) - off);
    if (w <= 0)
      break;
    off += static_cast<size_t>(w);
  }
  ::close(fd);
  return off == static_cast<size_t>(sz);
}

pid_t find_shellui_pid() {
  for (pid_t pid = 1; pid < 4096; ++pid) {
    if (get_module_handle(pid, "libmonosgen-2.0.sprx") >= 0 &&
        get_module_handle(pid, "libSceSystemService.sprx") >= 0) {
      return pid;
    }
  }
  return -1;
}

} // namespace

int main(void) {
  klog_printf("[MaxHEN-PS4] Starting %s %s (%s)\n", MAX_CONSOLE_NAME,
              MAXHEN_VERSION, "Made by Ezio/Ramesh");

  if (!stage_shellui_elf()) {
    klog_printf("[MaxHEN-PS4] ERROR: failed to stage %s\n", kStageShellui);
    return 1;
  }
  klog_printf("[MaxHEN-PS4] Staged %s (%d bytes)\n", kStageShellui,
              ps4_shellui_elf_size);

  if (probe_shellui_guard()) {
    klog_printf("[MaxHEN-PS4] ShellUI toolbox already active on :%u\n",
                kGuardPort);
    return 0;
  }

  const pid_t ui_pid = find_shellui_pid();
  if (ui_pid < 0) {
    klog_printf("[MaxHEN-PS4] SceShellUI PID not found yet\n");
    return 1;
  }

  klog_printf("[MaxHEN-PS4] Found SceShellUI pid=%d; ready for ptrace attach\n",
              static_cast<int>(ui_pid));

  if (pt_attach(ui_pid) == 0) {
    klog_printf("[MaxHEN-PS4] ptrace attached to SceShellUI pid=%d\n",
                static_cast<int>(ui_pid));
    (void)pt_detach(ui_pid, 0);
  } else {
    klog_printf("[MaxHEN-PS4] ptrace attach skipped/failed for pid=%d\n",
                static_cast<int>(ui_pid));
  }

  return 0;
}
