// SPDX-License-Identifier: GPL-3.0-or-later
/* A validated 672 layout is accepted without any firmware build flag. */
#include "platform/ps4/system/layout.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <ps4/kernel.h>

static int scans;
int kernel_copyout(intptr_t at, void *out, size_t size) {
  (void)at; (void)out; (void)size;
  return -1;
}
int pbs_ps4_layout_kernel(pbs_ps4_layout_read read, void *opaque,
                          uint64_t base, size_t size, pbs_ps4_firmware *out) {
  assert(read && !opaque && base == KERNEL_ADDRESS_IMAGE_BASE &&
         size == KERNEL_IMAGE_SIZE);
  ++scans;
  memset(out, 0, sizeof *out);
  out->layout_variant = PBS_PS4_LAYOUT_672;
  out->worker_caps = PBS_PS4_WORKER_MMAP;
  return 0;
}
int main(void) {
  const pbs_ps4_firmware *p = pbs_ps4_firmware_find(0x06720001u);
  assert(p && scans == 1);
  assert(p->layout_variant == PBS_PS4_LAYOUT_672);
  assert(p->worker_caps == PBS_PS4_WORKER_MMAP);
  puts("Layout acceptance: validated 672 profile selected without flags");
  return 0;
}
