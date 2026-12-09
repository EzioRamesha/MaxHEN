/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Unified kernel SDK header for PS5 (ps5-payload-sdk) and PS4 (ps4-payload-sdk).
 */
#pragma once

#if defined(__ORBIS__) || defined(PS4)
#include <ps4/kernel.h>
#include <stdint.h>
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
static inline uint32_t max_ps4_read_ucred_u32(pid_t pid, size_t off) {
  const intptr_t ucred = kernel_get_proc_ucred(pid);
  uint32_t val = 0;
  if (ucred)
    (void)kernel_copyout(ucred + (intptr_t)off, &val, sizeof(val));
  return val;
}
static inline uid_t kernel_get_ucred_uid(pid_t pid) {
  return (uid_t)max_ps4_read_ucred_u32(pid, 0x04);
}
static inline uid_t kernel_get_ucred_ruid(pid_t pid) {
  return (uid_t)max_ps4_read_ucred_u32(pid, 0x08);
}
static inline uid_t kernel_get_ucred_svuid(pid_t pid) {
  return (uid_t)max_ps4_read_ucred_u32(pid, 0x0c);
}
static inline gid_t kernel_get_ucred_rgid(pid_t pid) {
  return (gid_t)max_ps4_read_ucred_u32(pid, 0x14);
}
static inline gid_t kernel_get_ucred_svgid(pid_t pid) {
  return (gid_t)max_ps4_read_ucred_u32(pid, 0x18);
}
static inline intptr_t kernel_get_root_vnode(void) {
  intptr_t root = 0;
  if (KERNEL_ADDRESS_ROOTVNODE != 0)
    (void)kernel_copyout(KERNEL_ADDRESS_ROOTVNODE, &root, sizeof(root));
  return root;
}
#else
#include <ps5/kernel.h>
#endif
