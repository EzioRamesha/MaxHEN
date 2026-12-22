// SPDX-License-Identifier: GPL-3.0-or-later
/* Host regression for the PS5 session report and the single-instance guard. */
#include "platform/ps5/session_report.h"
#include "platform/ps5/instance_guard.h"
#include "common/diagnostics/problem_log.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char root[256];

static void path(char *out, size_t size, const char *name) {
  snprintf(out, size, "%s/%s", root, name);
}

static void put(const char *name, const char *text) {
  char file[320];
  path(file, sizeof file, name);
  FILE *f = fopen(file, "w");
  assert(f);
  fputs(text, f);
  fclose(f);
}

static int read_file(const char *name, char *out, size_t size) {
  char file[320];
  path(file, sizeof file, name);
  FILE *f = fopen(file, "r");
  if (!f) return -1;
  size_t n = fread(out, 1, size - 1, f);
  out[n] = 0;
  fclose(f);
  return 0;
}

int main(void) {
  snprintf(root, sizeof root, "/tmp/pbs-session-%d", (int)getpid());
  assert(!mkdir(root, 0777));
  char text[4096], file[320];

  /* Rotation keeps five reports, newest first, and drops the oldest. */
  for (int run = 0; run < 7; ++run) {
    pbs_session_rotate(root, "inject", ".txt", PBS_SESSION_REPORTS_KEPT);
    char line[32];
    snprintf(line, sizeof line, "run %d\n", run);
    put("inject.txt", line);
  }
  assert(!read_file("inject.txt", text, sizeof text) && !strcmp(text, "run 6\n"));
  assert(!read_file("inject.1.txt", text, sizeof text) && !strcmp(text, "run 5\n"));
  assert(!read_file("inject.4.txt", text, sizeof text) && !strcmp(text, "run 2\n"));
  assert(read_file("inject.5.txt", text, sizeof text));

  /* Previous-session classification. */
  pbs_previous_session previous;
  path(file, sizeof file, "session.state");
  pbs_session_previous(file, &previous);
  assert(previous.kind == PBS_PREVIOUS_FIRST_RUN);
  put("session.state", "running pid=7 started=1\n");
  pbs_session_previous(file, &previous);
  assert(previous.kind == PBS_PREVIOUS_UNCLEAN && !strcmp(previous.detail, "running pid=7 started=1"));
  put("session.state", "clean exit=0\n");
  pbs_session_previous(file, &previous);
  assert(previous.kind == PBS_PREVIOUS_CLEAN);
  put("session.state", "crashed sig=0b (SIGSEGV) rip=1\n");
  pbs_session_previous(file, &previous);
  assert(previous.kind == PBS_PREVIOUS_CRASHED);

  /* The state line is replaced, never appended to. */
  assert(!pbs_session_state_open(file, "running pid=1 started=2\n"));
  pbs_session_state_set("clean exit=0\n", 13);
  assert(!read_file("session.state", text, sizeof text) && !strcmp(text, "clean exit=0\n"));

  char label[32];
  pbs_session_firmware_label(0x13600007u, label, sizeof label);
  assert(!strcmp(label, "13.60 (0x13600007)"));
  pbs_session_firmware_label(0x05500008u, label, sizeof label);
  assert(!strcmp(label, "5.50 (0x05500008)"));

  /* Header: fixed keys an issue reader can scan. */
  pbs_session_info info;
  memset(&info, 0, sizeof info);
  info.version = "0.4.0"; info.revision = "native-request-v3"; info.firmware = 0x13600007u;
  info.profile = "0x13600007 exact"; info.arguments = "avserve 1080p";
  info.controller_compiled = 1; info.controller_enabled = 1; info.wall_time = 1795400151;
  info.image_base = 0x401000; info.previous = previous;
  path(file, sizeof file, "header.txt");
  FILE *header = fopen(file, "w");
  pbs_session_write_header(header, &info);
  pbs_session_section(header, "Capture attempt %u: %dx%d", 1u, 2560, 1440);
  fclose(header);
  assert(!read_file("header.txt", text, sizeof text));
  static const char *keys[] = {"PBS Session Report", "Report Version:    1",
    "Payload:           PBS-Payload 0.4.0 (native-request-v3)", "Date/Time:         2026-",
    "Firmware:          13.60 (0x13600007)", "Capture Profile:   0x13600007 exact",
    "Arguments:         avserve 1080p", "Previous Session:  crashed: crashed sig=0b",
    "inject.1.txt; attach it", "== Capture attempt 1: 2560x1440 [+"};
  for (unsigned i = 0; i < sizeof keys / sizeof *keys; ++i)
    if (!strstr(text, keys[i])) { fprintf(stderr, "missing %s\n%s", keys[i], text); return 1; }

  char crash[192];
  unsigned length = pbs_session_format_crash(crash, sizeof crash, SIGSEGV, 0x401234, 0, 0x401000);
  assert(length == strlen(crash));
  assert(strstr(crash, "CRASH sig=0b (SIGSEGV) rip=0000000000401234 address=0000000000000000 main+0x00000234"));

  /* A real fatal signal in a child: the report gets a Crash block, the
   * problem index the CRASH line and the state file says crashed. */
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    char report[320], problems[320], state[320];
    path(report, sizeof report, "crash-report.txt");
    path(problems, sizeof problems, "problems.txt");
    path(state, sizeof state, "crash.state");
    pbs_problem_open(problems, "context=test");
    pbs_session_state_open(state, "running pid=1 started=1\n");
    int fd = open(report, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    pbs_session_install_crash_handler(fd, (uintptr_t)main);
    raise(SIGSEGV);
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGSEGV);
  assert(!read_file("crash-report.txt", text, sizeof text));
  assert(strstr(text, "== Crash ==") && strstr(text, "CRASH sig=0b (SIGSEGV)"));
  assert(!read_file("problems.txt", text, sizeof text) && strstr(text, "CRASH sig=0b"));
  assert(!read_file("crash.state", text, sizeof text) && !strncmp(text, "crashed sig=0b", 14));
  path(file, sizeof file, "crash.state");
  pbs_session_previous(file, &previous);
  assert(previous.kind == PBS_PREVIOUS_CRASHED);

  /* Single instance: the second guard on the same port is refused and the
   * port is free again once the owner closes (or dies). */
  int first = -1, second = -1;
  const int port = 39000 + (int)(getpid() % 500);
  assert(pbs_instance_acquire(&first, port) == PBS_INSTANCE_ACQUIRED);
  assert(pbs_instance_acquire(&second, port) == PBS_INSTANCE_RUNNING && second == -1);
  close(first);
  assert(pbs_instance_acquire(&second, port) == PBS_INSTANCE_ACQUIRED);
  close(second);

  char command[300];
  snprintf(command, sizeof command, "rm -rf '%s'", root);
  assert(!system(command));
  puts("PASS: session report rotation, previous-run state, header, crash block and single instance");
  return 0;
}
