// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/ps4/system/kernel_write.h"

#include <ps4/kernel.h>
#include <string.h>

/* The SDK exposes these as writable globals; the payload re-points COPYIN. */
extern intptr_t KERNEL_ADDRESS_COPYIN;
extern const intptr_t KERNEL_ADDRESS_COPYOUT;

/* copyin(const void *udaddr, void *kaddr, size_t len):
 * push rbp; mov rbp,rsp; mov r10,rsi; add r10,rdx; cmp r10,rsp
 * copyinstr shares this prologue on 14.x, so the body must also contain the
 * qword rep movs that only the plain copyin uses. */
static const unsigned char copyin_prologue[] = {
    0x55, 0x48, 0x89, 0xe5, 0x49, 0x89, 0xf2, 0x49, 0x01, 0xd2, 0x49, 0x39,
    0xe2};
static const unsigned char rep_movsq[] = {0xf3, 0x48, 0xa5};

static int ready;
static int initialized;

static int find_copyin(intptr_t *out, unsigned *seen, FILE *log) {
  enum { WINDOW = 0x2000, BODY = 0x100 };
  unsigned char buf[WINDOW];
  const intptr_t start = KERNEL_ADDRESS_COPYOUT;
  if (!start || !KERNEL_ADDRESS_IMAGE_BASE) return -1;
  if (kernel_copyout(start, buf, sizeof buf)) return -1;
  int found = -1, matches = 0;
  for (size_t i = 0; i + sizeof copyin_prologue + BODY <= sizeof buf; ++i) {
    if (memcmp(buf + i, copyin_prologue, sizeof copyin_prologue)) continue;
    ++*seen;
    int plain = 0;
    for (size_t j = 0; j + sizeof rep_movsq <= BODY; ++j) {
      if (!memcmp(buf + i + j, rep_movsq, sizeof rep_movsq)) {
        plain = 1;
        break;
      }
    }
    if (!plain) continue;
    found = (int)i;
    if (++matches > 1) {
      if (log) fprintf(log, "kwrite: ambiguous copyin candidates\n");
      return -1;
    }
  }
  if (matches != 1) return -1;
  *out = start + found;
  return 0;
}

int pbs_ps4_kernel_write_init(FILE *log) {
  if (initialized) return ready ? 0 : -1;
  initialized = 1;
  intptr_t real = 0;
  unsigned seen = 0;
  if (find_copyin(&real, &seen, log)) {
    if (log)
      fprintf(log, "kwrite: copyin discovery failed near copyout=%p (%u prologues)\n",
              (void *)KERNEL_ADDRESS_COPYOUT, seen);
    return -1;
  }
  if (KERNEL_ADDRESS_COPYIN != real) {
    if (log)
      fprintf(log, "kwrite: copyin repointed +%lx -> +%lx\n",
              (long)(KERNEL_ADDRESS_COPYIN - KERNEL_ADDRESS_IMAGE_BASE),
              (long)(real - KERNEL_ADDRESS_IMAGE_BASE));
    KERNEL_ADDRESS_COPYIN = real;
  } else if (log) {
    fprintf(log, "kwrite: copyin already correct (+%lx)\n",
            (long)(real - KERNEL_ADDRESS_IMAGE_BASE));
  }
  ready = 1;
  return 0;
}

int pbs_ps4_kernel_write_ready(void) { return ready; }
