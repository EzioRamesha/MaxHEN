// SPDX-License-Identifier: GPL-3.0-or-later
/* Session report implementation; see session_report.h for the contract. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* REG_RIP for the host regression build */
#endif
#include "platform/ps5/session_report.h"
#include "common/diagnostics/problem_log.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if !defined(PBS_SESSION_NO_CRASH_CONTEXT)
#include <ucontext.h>
#endif

static int session_state_fd = -1;
static int session_report_fd = -1;
static uintptr_t session_image_base;
static struct timespec session_start;

static double session_elapsed(void) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (double)(now.tv_sec - session_start.tv_sec) +
         (double)(now.tv_nsec - session_start.tv_nsec) / 1e9;
}

void pbs_session_rotate(const char *dir, const char *stem, const char *ext,
                        unsigned keep) {
  if (!dir || !stem || !ext || keep < 2) return;
  char from[256], to[256];
  snprintf(to, sizeof to, "%s/%s.%u%s", dir, stem, keep - 1, ext);
  unlink(to);
  for (unsigned n = keep - 1; n > 1; --n) {
    snprintf(from, sizeof from, "%s/%s.%u%s", dir, stem, n - 1, ext);
    snprintf(to, sizeof to, "%s/%s.%u%s", dir, stem, n, ext);
    rename(from, to);
  }
  snprintf(from, sizeof from, "%s/%s%s", dir, stem, ext);
  snprintf(to, sizeof to, "%s/%s.1%s", dir, stem, ext);
  rename(from, to);
}

const char *pbs_previous_kind_name(pbs_previous_kind kind) {
  switch (kind) {
    case PBS_PREVIOUS_FIRST_RUN: return "none (first run or folder cleared)";
    case PBS_PREVIOUS_CLEAN: return "ended cleanly";
    case PBS_PREVIOUS_UNCLEAN: return "did not finish (killed, hung or console powered off)";
    case PBS_PREVIOUS_CRASHED: return "crashed";
  }
  return "unknown";
}

void pbs_session_previous(const char *state_path, pbs_previous_session *out) {
  memset(out, 0, sizeof *out);
  out->kind = PBS_PREVIOUS_FIRST_RUN;
  int fd = state_path ? open(state_path, O_RDONLY) : -1;
  if (fd < 0) return;
  ssize_t n = read(fd, out->detail, sizeof out->detail - 1);
  close(fd);
  if (n <= 0) { out->detail[0] = 0; out->kind = PBS_PREVIOUS_UNCLEAN; return; }
  out->detail[n] = 0;
  char *newline = strchr(out->detail, '\n');
  if (newline) *newline = 0;
  if (!strncmp(out->detail, "clean", 5)) out->kind = PBS_PREVIOUS_CLEAN;
  else if (!strncmp(out->detail, "crashed", 7)) out->kind = PBS_PREVIOUS_CRASHED;
  else out->kind = PBS_PREVIOUS_UNCLEAN; /* "running" or anything unreadable */
}

void pbs_session_state_set(const char *line, unsigned length) {
  if (session_state_fd < 0 || !line) return;
  if (lseek(session_state_fd, 0, SEEK_SET) < 0) return;
  while (length) {
    ssize_t written = write(session_state_fd, line, length);
    if (written <= 0) {
      if (written < 0 && errno == EINTR) continue;
      return;
    }
    line += written;
    length -= (unsigned)written;
  }
  off_t end = lseek(session_state_fd, 0, SEEK_CUR);
  /* A failed truncate leaves a longer stale tail; the first line still wins. */
  if (end >= 0 && ftruncate(session_state_fd, end)) return;
  (void)fsync(session_state_fd);
}

void pbs_session_sync(FILE *report) {
  if (!report) return;
  fflush(report);
  (void)fsync(fileno(report));
}

void pbs_session_sync_directory(const char *path) {
  int fd = path ? open(path, O_RDONLY) : -1;
  if (fd < 0) return;
  (void)fsync(fd);
  close(fd);
}

int pbs_session_state_open(const char *path, const char *running_line) {
  if (session_state_fd >= 0) close(session_state_fd);
  session_state_fd = open(path, O_WRONLY | O_CREAT, 0666);
  if (session_state_fd < 0) return -1;
  if (running_line) pbs_session_state_set(running_line, (unsigned)strlen(running_line));
  return 0;
}

void pbs_session_firmware_label(uint32_t firmware, char *out, size_t size) {
  snprintf(out, size, "%x.%02x (0x%08x)", (unsigned)(firmware >> 24),
           (unsigned)((firmware >> 16) & 0xffu), (unsigned)firmware);
}

void pbs_session_write_header(FILE *report, const pbs_session_info *info) {
  clock_gettime(CLOCK_MONOTONIC, &session_start);
  if (!report || !info) return;
  char firmware[32], date[40] = "unavailable";
  pbs_session_firmware_label(info->firmware, firmware, sizeof firmware);
  if (info->wall_time > 0) {
    time_t when = (time_t)info->wall_time;
    struct tm utc;
    if (gmtime_r(&when, &utc)) strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S UTC", &utc);
  }
  fprintf(report,
          "PBS Session Report\n"
          "==================\n"
          "Report Version:    %d\n"
          "Payload:           PBS-Payload %s (%s)\n"
          "Date/Time:         %s\n"
          "Firmware:          %s\n"
          "Capture Profile:   %s\n"
          "Arguments:         %s\n"
          "Controller:        compiled=%d enabled=%d\n"
          "Image Base:        main=0x%llx\n"
          "Previous Session:  %s%s%s\n"
          "Files:             problems.txt (this session's problems), inject.1-%u.txt (previous sessions),"
          " controller.log, session.state\n",
          PBS_SESSION_REPORT_VERSION, info->version ? info->version : "unknown",
          info->revision ? info->revision : "-", date, firmware,
          info->profile ? info->profile : "-",
          info->arguments && *info->arguments ? info->arguments : "(defaults)",
          info->controller_compiled, info->controller_enabled,
          (unsigned long long)info->image_base,
          pbs_previous_kind_name(info->previous.kind),
          info->previous.detail[0] ? ": " : "", info->previous.detail,
          PBS_SESSION_REPORTS_KEPT - 1);
  if (info->previous.kind == PBS_PREVIOUS_CRASHED || info->previous.kind == PBS_PREVIOUS_UNCLEAN)
    fputs("                   The previous report is inject.1.txt; attach it with this one.\n", report);
}

void pbs_session_section(FILE *report, const char *title, ...) {
  if (!report || !title) return;
  char text[160];
  va_list arguments;
  va_start(arguments, title);
  vsnprintf(text, sizeof text, title, arguments);
  va_end(arguments);
  fprintf(report, "\n== %s [+%.3fs] ==\n", text, session_elapsed());
  pbs_session_sync(report);
}

static unsigned put_text(char *out, unsigned size, unsigned at, const char *text) {
  while (*text && at + 1 < size) out[at++] = *text++;
  return at;
}

static unsigned put_hex(char *out, unsigned size, unsigned at, uint64_t value, int digits) {
  static const char hex[] = "0123456789abcdef";
  for (int i = digits - 1; i >= 0 && at + 1 < size; --i)
    out[at++] = hex[(value >> (i * 4)) & 15u];
  return at;
}

static const char *signal_name(int signal_number) {
  switch (signal_number) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE";
    case SIGABRT: return "SIGABRT";
  }
  return "signal";
}

unsigned pbs_session_format_crash(char *out, unsigned size, int signal_number,
                                  uint64_t rip, uint64_t address,
                                  uintptr_t image_base) {
  if (!out || !size) return 0;
  unsigned at = 0;
  at = put_text(out, size, at, "CRASH sig=");
  at = put_hex(out, size, at, (uint64_t)signal_number, 2);
  at = put_text(out, size, at, " (");
  at = put_text(out, size, at, signal_name(signal_number));
  at = put_text(out, size, at, ") rip=");
  at = put_hex(out, size, at, rip, 16);
  at = put_text(out, size, at, " address=");
  at = put_hex(out, size, at, address, 16);
  if (image_base) {
    at = put_text(out, size, at, rip >= image_base ? " main+0x" : " main-0x");
    at = put_hex(out, size, at, rip >= image_base ? rip - image_base : image_base - rip, 8);
  }
  at = put_text(out, size, at, "\n");
  out[at] = 0;
  return at;
}

static void write_all(int fd, const char *text, unsigned length) {
  while (fd >= 0 && length) {
    ssize_t written = write(fd, text, length);
    if (written <= 0) {
      if (written < 0 && errno == EINTR) continue;
      return;
    }
    text += written;
    length -= (unsigned)written;
  }
}

static void crash_handler(int signal_number, siginfo_t *info, void *context) {
  uint64_t rip = 0;
#if !defined(PBS_SESSION_NO_CRASH_CONTEXT)
#if defined(__linux__)
  rip = (uint64_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
#else
  rip = (uint64_t)((ucontext_t *)context)->uc_mcontext.mc_rip;
#endif
#else
  (void)context;
#endif
  char line[192];
  unsigned length = pbs_session_format_crash(line, sizeof line, signal_number, rip,
                                             (uint64_t)(uintptr_t)info->si_addr,
                                             session_image_base);
  static const char header[] = "\n== Crash ==\n";
  write_all(session_report_fd, header, sizeof header - 1);
  write_all(session_report_fd, line, length);
  static const char hint[] =
      "The payload stopped on a fatal signal. Report this file with inject.1.txt;"
      " rip/main+offset locate the faulting code.\n";
  write_all(session_report_fd, hint, sizeof hint - 1);
  if (session_report_fd >= 0) (void)fsync(session_report_fd);
  pbs_problem_raw(line, length);
  char state[200] = "crashed ";
  unsigned state_length = 8;
  /* Skip the "CRASH " prefix: the state line starts with its own keyword. */
  for (unsigned i = 6; i < length && state_length + 1 < sizeof state; ++i)
    state[state_length++] = line[i];
  pbs_session_state_set(state, state_length);
  _exit(128 + signal_number);
}

void pbs_session_install_crash_handler(int report_fd, uintptr_t image_base) {
  session_report_fd = report_fd;
  session_image_base = image_base;
  struct sigaction action;
  memset(&action, 0, sizeof action);
  action.sa_sigaction = crash_handler;
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  sigaction(SIGSEGV, &action, NULL);
  sigaction(SIGBUS, &action, NULL);
  sigaction(SIGILL, &action, NULL);
  sigaction(SIGFPE, &action, NULL);
  sigaction(SIGABRT, &action, NULL);
}
