/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Unified kernel SDK header for PS5 (ps5-payload-sdk) and PS4 (ps4-payload-sdk).
 */
#pragma once

#if defined(__ORBIS__) || defined(PS4)
#include <ps4/kernel.h>
#include <sys/mman.h>
#include <unistd.h>
static inline int kernel_mprotect(pid_t pid, intptr_t addr, size_t len,
                                  int prot) {
  if (pid == getpid())
    return mprotect((void *)addr, len, prot);
  (void)addr;
  (void)len;
  (void)prot;
  return 0;
}
#else
#include <ps5/kernel.h>
#endif
