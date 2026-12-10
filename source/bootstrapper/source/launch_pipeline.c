/* Copyright (C) 2026 MaxHEN / LightningMods */

#include "launch_pipeline.h"

#include "bootstrap_notify.h"
#include "kstuff_probe.h"

#include <elfldr_remote.h>
#include <max/log.h>
#include <max/notify.h>
#include <max/proc_query.h>
#include <max/ready.h>
#include <max/runtime_bins.h>
#include <max/system_tmp.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

extern uint8_t daemon_start[];
extern const unsigned int daemon_size;
extern uint8_t util_start[];
extern const unsigned int util_size;
extern uint8_t max_elfldr_start[];
extern const unsigned int max_elfldr_size;
extern uint8_t shellui_start[];
extern const unsigned int shellui_size;

int sceKernelGetProcessName(int pid, char *name);

typedef struct LaunchContext {
  uint16_t loader_port;
} LaunchContext;

static bool stop_owned_service(const char *ready_name,
                               const char *expected_process_name) {
  pid_t pid = -1;
  if (!max_ready_read_pid(ready_name, &pid) || pid <= 1) {
    max_ready_clear(ready_name);
    return false;
  }

  char process_name[32] = {0};
  if (!max_proc_is_alive(pid) ||
      sceKernelGetProcessName(pid, process_name) != 0 ||
      strcmp(process_name, expected_process_name) != 0) {
    LOG_WARN("Ignoring stale %s ownership marker pid=%d", ready_name,
             (int)pid);
    max_ready_clear(ready_name);
    return false;
  }

  LOG_INFO("Stopping owned %s pid=%d", ready_name, (int)pid);
  if (kill(pid, SIGKILL) != 0 && errno != ESRCH) {
    LOG_ERROR("Failed to stop owned %s pid=%d: %s", ready_name, (int)pid,
              strerror(errno));
  } else {
    for (int waited = 0; waited < 3000 && max_proc_is_alive(pid);
         waited += 100) {
      usleep(100 * 1000);
    }
    if (max_proc_is_alive(pid)) {
      LOG_WARN("Owned %s pid=%d still alive after 3s SIGKILL wait", ready_name,
               (int)pid);
    }
  }
  max_ready_clear(ready_name);
  return true;
}

static bool loader_available(uint16_t port) {
  return port == MAX_ELFLDR_PORT ? elfldr_remote_max_available()
                                   : elfldr_remote_available_on(port);
}

static bool wait_max_loader(int timeout_ms) {
  const int poll_ms = 200;
  for (int waited = 0; waited < timeout_ms; waited += poll_ms) {
    if (elfldr_remote_max_available())
      return true;
    usleep((useconds_t)poll_ms * 1000);
  }
  return false;
}

static bool ensure_private_loader(void) {
  if (elfldr_remote_max_available()) {
    LOG_WARN("embedded elfldr :9020 already available");
    return true;
  }

  LOG_DEBUG("Starting embedded elfldr on %u via external %u ...",
            MAX_ELFLDR_PORT, ELFLDR_REMOTE_PORT);
  if (!elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, max_elfldr_start,
                                   max_elfldr_size)) {
    LOG_ERROR("  embedded elfldr launch send failed");
    return false;
  }

  if (wait_max_loader(10000)) {
    LOG_DEBUG("  embedded elfldr :9020 ready");
    return true;
  }

  LOG_DEBUG("  embedded elfldr :9020 did not become ready");
  return false;
}

static bool stage_runtime_binaries(void) {
  const max_runtime_bin_spec_t specs[] = {
      {MAX_RUNTIME_BIN_ELFLDR, max_elfldr_start, max_elfldr_size},
      {MAX_RUNTIME_BIN_UTIL, util_start, util_size},
      {MAX_RUNTIME_BIN_DAEMON, daemon_start, daemon_size},
      {MAX_RUNTIME_BIN_SHELLUI, shellui_start, shellui_size},
  };
  size_t written = 0;
  if (!max_runtime_bins_stage(specs, sizeof(specs) / sizeof(specs[0]),
                                &written)) {
    LOG_ERROR("Failed to stage runtime binaries under %s",
              MAX_RUNTIME_BIN_DIR);
    return false;
  }
  LOG_INFO("Runtime binaries staged in %s (updated %zu/%zu files)",
           MAX_RUNTIME_BIN_DIR, written, sizeof(specs) / sizeof(specs[0]));
  return true;
}

static bool launch_staged_service(LaunchContext *context, const char *bin_name,
                                  const uint8_t *fallback_elf,
                                  size_t fallback_size, const char *label,
                                  const char *wait_name, pid_t *pid_out) {
  if (pid_out)
    *pid_out = -1;

  if (context->loader_port == MAX_ELFLDR_PORT &&
      loader_available(MAX_ELFLDR_PORT)) {
    char staged_path[256] = {0};
    if (max_runtime_bin_verify(bin_name, staged_path, sizeof(staged_path))) {
      LOG_DEBUG("%u file URI: %s (%s)", MAX_ELFLDR_PORT, staged_path, label);
      const pid_t pid =
          elfldr_remote_max_launch_file_get_pid(staged_path, NULL);
      if (pid > 1) {
        LOG_DEBUG("  spawned %s pid=%d via :9020 file URI", label, (int)pid);
        if (pid_out)
          *pid_out = pid;
        return true;
      }
      LOG_WARN("  file URI launch via :9020 failed for %s; falling back to :9021 raw bytes",
               label);
    }
    context->loader_port = ELFLDR_REMOTE_PORT;
  } else if (context->loader_port != ELFLDR_REMOTE_PORT &&
             !loader_available(context->loader_port)) {
    context->loader_port = ELFLDR_REMOTE_PORT;
  }

  /* External :9021 may predate elfldr v0.22 (no file:// URI support): always
   * send raw ELF bytes when using :9021. */
  LOG_DEBUG("%u memory ELF: %s (%zu bytes)", context->loader_port, label,
            fallback_size);
  if (!elfldr_remote_send_bytes_to(context->loader_port, fallback_elf,
                                   fallback_size)) {
    if (context->loader_port != ELFLDR_REMOTE_PORT &&
        elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, fallback_elf,
                                    fallback_size)) {
      LOG_ERROR("  send via %u failed; fallback %u accepted %s",
                context->loader_port, ELFLDR_REMOTE_PORT, label);
      context->loader_port = ELFLDR_REMOTE_PORT;
    } else {
      LOG_ERROR("  send FAILED %s", label);
      return false;
    }
  }

  for (int i = 0; i < 30; ++i) {
    const pid_t pid = wait_name ? max_find_pid_substr(wait_name) : -1;
    if (pid > 1) {
      LOG_DEBUG("  running: %s pid=%d", wait_name, (int)pid);
      if (pid_out)
        *pid_out = pid;
      return true;
    }
    sleep(1);
  }
  LOG_DEBUG("  sent %s (process name not seen yet, continuing)", label);
  return true;
}

static bool stop_other_hens(void) {
  static const char *const kOtherPrefixes[] = {
      "etaHEN",
      "onion_",
      "nexHEN",
      "PIZZA",
      "pizza",
  };
  const pid_t self = getpid();
  bool took_over = false;

  for (int round = 0; round < 30; ++round) {
    bool alive_any = false;
    for (size_t i = 0; i < sizeof(kOtherPrefixes) / sizeof(kOtherPrefixes[0]);
         ++i) {
      const pid_t pid = max_find_pid_substr(kOtherPrefixes[i]);
      if (pid <= 1 || pid == self)
        continue;
      alive_any = true;
      took_over = true;
      LOG_INFO("Stopping existing HEN process '%s' pid=%d", kOtherPrefixes[i],
               (int)pid);
      (void)kill(pid, SIGKILL);
    }
    if (!alive_any)
      break;
    usleep(100 * 1000);
  }
  return took_over;
}

static void restart_shellui_for_takeover(void) {
  const pid_t old_pid = max_find_pid("SceShellUI");
  if (old_pid <= 1)
    return;
  LOG_INFO("Restarting SceShellUI pid=%d for clean HEN takeover", (int)old_pid);
  (void)kill(old_pid, SIGKILL);
  for (int waited = 0; waited < 15000; waited += 100) {
    const pid_t fresh = max_find_pid("SceShellUI");
    if (fresh > 1 && fresh != old_pid) {
      LOG_INFO("SceShellUI restarted pid=%d", (int)fresh);
      sleep(3);
      return;
    }
    usleep(100 * 1000);
  }
  LOG_WARN("Timed out waiting for SceShellUI restart");
}

static void prepare_service_markers(void) {
  const bool took_over = stop_other_hens();
  const bool stopped_daemon =
      stop_owned_service(MAX_READY_DAEMON, "max_daemon.elf");
  (void)stop_owned_service(MAX_READY_UTIL, "max_util.elf");
  max_ready_clear(MAX_READY_KSTUFF);
  max_ready_clear(MAX_FLAG_UTIL_BOOTED);
  max_ready_clear(MAX_FLAG_FPS_OVERLAY);
  if (took_over || stopped_daemon)
    restart_shellui_for_takeover();
}

static bool launch_util(LaunchContext *context) {
  pid_t pid = -1;
  LOG_DEBUG("Starting util via %u ...", context->loader_port);
  if (!launch_staged_service(context, MAX_RUNTIME_BIN_UTIL, util_start,
                             util_size, "util", "max_util.elf", &pid)) {
    bootstrap_notify("notify.elfldr.launch_util");
    return false;
  }
  const bool ready = pid > 1 ? max_ready_wait_pid(MAX_READY_UTIL, pid, 15000, 200)
                             : max_ready_wait(MAX_READY_UTIL, 15000, 200);
  if (!ready)
    LOG_WARN("util ready timeout -- continuing (process may still be starting)");
  return true;
}

/* The user already loaded kstuff. Signal ready and do not start another copy. */
static void note_user_kstuff(void) {
  LOG_INFO("user kstuff already loaded");
  max_ready_signal(MAX_READY_KSTUFF);
}

static bool write_all_fd(int fd, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    const ssize_t n = write(fd, buf + off, len - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (n == 0)
      return false;
    off += (size_t)n;
  }
  return true;
}

static bool read_all_fd(int fd, uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    const ssize_t n = read(fd, buf + off, len - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (n == 0)
      return false;
    off += (size_t)n;
  }
  return true;
}

static void put_le32(uint8_t *dst, uint32_t v) {
  dst[0] = (uint8_t)(v & 0xffu);
  dst[1] = (uint8_t)((v >> 8) & 0xffu);
  dst[2] = (uint8_t)((v >> 16) & 0xffu);
  dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static bool request_util_download_kstuff(void) {
  const int sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock < 0)
    return false;

  struct timeval tv = {.tv_sec = 65, .tv_usec = 0};
  (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s",
           MAX_SYSTEM_TMP_UTIL_SOCKET);
  if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(sock);
    return false;
  }

  /* ONIP v1 DaemonRpc frame for BREW_UTIL_DOWNLOAD_KSTUFF (0x800000Eu). */
  uint8_t req[24];
  memset(req, 0, sizeof(req));
  put_le32(req + 0, 0x50494E4Fu);
  req[4] = 1;
  req[5] = 0;
  req[6] = 1;
  req[7] = 0;
  put_le32(req + 8, 0x800000Eu);
  put_le32(req + 12, 1u);

  uint8_t resp[24];
  const bool io_ok =
      write_all_fd(sock, req, sizeof(req)) && read_all_fd(sock, resp, sizeof(resp));
  close(sock);
  if (!io_ok)
    return false;

  const uint32_t magic = (uint32_t)resp[0] | ((uint32_t)resp[1] << 8) |
                         ((uint32_t)resp[2] << 16) | ((uint32_t)resp[3] << 24);
  const int32_t status = (int32_t)((uint32_t)resp[16] | ((uint32_t)resp[17] << 8) |
                                   ((uint32_t)resp[18] << 16) |
                                   ((uint32_t)resp[19] << 24));
  return magic == 0x50494E4Fu && status == 0;
}

static bool fetch_and_inject_kstuff(LaunchContext *context) {
  static const char kStagedKstuff[] = "/data/MaxHEN/tmp/kstuff.elf";
  max_notify_debug(/*show_watermark=*/0, "Fetching latest kstuff-ng...");
  LOG_INFO("kstuff not loaded; fetching latest EchoStretch/kstuff-ng release");

  if (!request_util_download_kstuff()) {
    LOG_ERROR("util failed to fetch latest kstuff.elf");
    return false;
  }

  const int fd = open(kStagedKstuff, O_RDONLY);
  if (fd < 0) {
    LOG_ERROR("cannot open staged %s", kStagedKstuff);
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < 4096 ||
      st.st_size > 32 * 1024 * 1024) {
    close(fd);
    unlink(kStagedKstuff);
    return false;
  }
  const size_t elf_size = (size_t)st.st_size;
  uint8_t *elf_buf = (uint8_t *)malloc(elf_size);
  if (!elf_buf) {
    close(fd);
    unlink(kStagedKstuff);
    return false;
  }
  const bool read_ok = read_all_fd(fd, elf_buf, elf_size);
  close(fd);
  unlink(kStagedKstuff);
  if (!read_ok || memcmp(elf_buf, "\x7f" "ELF", 4) != 0) {
    free(elf_buf);
    LOG_ERROR("staged kstuff.elf failed ELF check");
    return false;
  }

  bool sent = elfldr_remote_send_bytes_to(context->loader_port, elf_buf, elf_size);
  if (!sent && context->loader_port != ELFLDR_REMOTE_PORT) {
    sent = elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, elf_buf, elf_size);
    if (sent)
      context->loader_port = ELFLDR_REMOTE_PORT;
  }
  free(elf_buf);
  if (!sent) {
    LOG_ERROR("failed to send kstuff.elf to elfldr");
    return false;
  }

  for (int i = 0; i < 50; ++i) {
    if (kstuff_mprotect_available()) {
      LOG_INFO("latest kstuff injected and active");
      return true;
    }
    usleep(200 * 1000);
  }
  LOG_ERROR("kstuff.elf injected but mprotect probe stayed false");
  return false;
}

static bool launch_daemon(LaunchContext *context) {
  pid_t pid = -1;
  LOG_DEBUG("Starting daemon via %u (toolbox inject) ...",
            context->loader_port);
  if (!launch_staged_service(context, MAX_RUNTIME_BIN_DAEMON, daemon_start,
                             daemon_size, "daemon", "max_daemon.elf", &pid)) {
    bootstrap_notify("notify.elfldr.launch_daemon");
    return false;
  }
  const bool ready = pid > 1 ? max_ready_wait_pid(MAX_READY_DAEMON, pid, 20000, 200)
                             : max_ready_wait(MAX_READY_DAEMON, 20000, 200);
  if (!ready)
    LOG_WARN("daemon ready timeout -- continuing");
  return true;
}

int bootstrap_launch_services(void) {
  const bool had_kstuff = kstuff_mprotect_available();

  if (!elfldr_remote_available()) {
    LOG_DEBUG("FATAL: no elfldr on 127.0.0.1:9021");
    bootstrap_notify("notify.elfldr.need_9021");
    return -2;
  }

  prepare_service_markers();
  if (!stage_runtime_binaries()) {
    bootstrap_notify("notify.elfldr.launch_daemon");
    return -2;
  }

  LaunchContext context = {
      .loader_port = ensure_private_loader() ? MAX_ELFLDR_PORT
                                             : ELFLDR_REMOTE_PORT,
  };
  LOG_DEBUG("payload loader port: %u", context.loader_port);
  LOG_DEBUG("launching staged ELFs (serialized)");
  sleep(3);

  if (!launch_util(&context))
    return -2;
  if (!had_kstuff && !fetch_and_inject_kstuff(&context)) {
    max_notify_debug(/*show_watermark=*/0, "notify.kstuff.not_loaded");
    return -2;
  }
  note_user_kstuff();
  return launch_daemon(&context) ? 0 : -2;
}
