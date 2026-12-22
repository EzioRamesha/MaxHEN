// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
/* Per-launch session report for the PS5 payload, modelled on macOS crash
 * reports: a fixed key/value header that answers "what ran, where, and how
 * did the previous run end", a timeline split into sections, and a summary
 * that names the first problem and what to do about it.
 *
 * Files under /data/pbs (all bounded, nothing grows across launches):
 *   inject.txt            this session's report
 *   inject.1.txt..4.txt   the four previous sessions, newest first
 *   problems.txt          compact problem index of this session
 *   session.state         one line: running / clean / crashed, read at the
 *                         next launch to report how the previous run ended
 *
 * The crash handler is async-signal-safe: it only uses write(2), lseek(2),
 * ftruncate(2) and _exit(2) on descriptors opened in advance. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PBS_SESSION_REPORT_VERSION 1
#define PBS_SESSION_REPORTS_KEPT 5u

typedef enum {
  PBS_PREVIOUS_FIRST_RUN = 0, /* no state file: first launch or folder cleared */
  PBS_PREVIOUS_CLEAN = 1,     /* the previous run reached its summary */
  PBS_PREVIOUS_UNCLEAN = 2,   /* still "running": killed, hung or power loss */
  PBS_PREVIOUS_CRASHED = 3    /* a fatal signal was caught and recorded */
} pbs_previous_kind;

typedef struct {
  pbs_previous_kind kind;
  char detail[160]; /* the previous state line, without its newline */
} pbs_previous_session;

typedef struct {
  const char *version;        /* "0.4.0" */
  const char *revision;       /* runtime request revision */
  uint32_t firmware;
  const char *profile;        /* "1360 exact", "1160 family-range", "missing" */
  const char *arguments;      /* launch arguments as received */
  int controller_compiled, controller_enabled;
  long long wall_time;        /* time(NULL); <= 0 when the clock is unusable */
  uintptr_t image_base;       /* address of main(), to map a crash RIP */
  pbs_previous_session previous;
} pbs_session_info;

/* Shift <dir>/<stem><ext> to <stem>.1<ext>, ... keeping `keep` files in
 * total. The oldest is removed. Missing files are skipped. */
void pbs_session_rotate(const char *dir, const char *stem, const char *ext,
                        unsigned keep);

/* Classify the previous run from its state file. */
void pbs_session_previous(const char *state_path, pbs_previous_session *out);
const char *pbs_previous_kind_name(pbs_previous_kind kind);

/* Open the state file for this process and mark it running. Returns 0 on
 * success; later updates are best effort. */
int pbs_session_state_open(const char *path, const char *running_line);
/* Replace the state line and fsync it. Async-signal-safe. */
void pbs_session_state_set(const char *line, unsigned length);

/* Push a report to disk: fflush plus fsync. Writes that only reached the
 * kernel are lost when the whole console crashes, and a console crash is
 * exactly the failure these files must survive. */
void pbs_session_sync(FILE *report);
/* fsync a directory so a file created or renamed inside it survives a crash. */
void pbs_session_sync_directory(const char *path);

/* "13.60 (0x13600007)" */
void pbs_session_firmware_label(uint32_t firmware, char *out, size_t size);

void pbs_session_write_header(FILE *report, const pbs_session_info *info);

/* "\n== <title> [+12.345s] ==\n", the offset counted from the header. The
 * report is synced to disk at every section, so the last section survives a
 * console crash during the step it introduces. */
void pbs_session_section(FILE *report, const char *title, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* Route SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGABRT to a handler that appends a
 * CRASH block to report_fd and to the problem index, marks the state file
 * "crashed" and exits with 128+signal. */
void pbs_session_install_crash_handler(int report_fd, uintptr_t image_base);

/* Format the crash block; exposed for host tests. Returns its length. */
unsigned pbs_session_format_crash(char *out, unsigned size, int signal_number,
                                  uint64_t rip, uint64_t address,
                                  uintptr_t image_base);
