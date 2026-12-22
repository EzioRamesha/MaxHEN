// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#ifndef PBS_TEST_FW_VERSION
#define PBS_TEST_FW_VERSION 0x11008001u
#endif
static inline uint32_t kernel_get_fw_version(void) { return PBS_TEST_FW_VERSION; }
int kernel_dynlib_handle(pid_t pid, const char *basename, uint32_t *handle);
intptr_t kernel_dynlib_mapbase_addr(pid_t pid, uint32_t handle);
#ifdef PBS_TEST_CONTROL
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#define KERNEL_ADDRESS_IMAGE_BASE ((intptr_t)0x10000000)
int kernel_copyout(intptr_t address, void *data, size_t size);
int kernel_copyin(const void *data, intptr_t address, size_t size);
typedef struct dynlib_obj {
  uintptr_t next;
  uintptr_t path;
  uint64_t unknown0[2];
  uint32_t refcount;
  uint64_t handle;
  uintptr_t mapbase;
  uintptr_t mapsize;
  uintptr_t textsize;
  uintptr_t database;
  size_t datasize;
} dynlib_obj_t;
int kernel_dynlib_handle(pid_t pid, const char *basename, uint32_t *handle);
int kernel_dynlib_obj(pid_t pid, uint32_t handle, dynlib_obj_t *obj);
#endif
#ifdef PBS_TEST_CREDENTIALS
/* Identity accessors used by platform/ps4/system/credentials.c. */
extern const intptr_t KERNEL_ADDRESS_PRISON0;
extern const intptr_t KERNEL_ADDRESS_ROOTVNODE;
int32_t kernel_set_ucred_uid(pid_t pid, uid_t uid);
int32_t kernel_set_ucred_ruid(pid_t pid, uid_t uid);
int32_t kernel_set_ucred_svuid(pid_t pid, uid_t uid);
int32_t kernel_set_ucred_rgid(pid_t pid, gid_t gid);
int32_t kernel_set_ucred_svgid(pid_t pid, gid_t gid);
uint64_t kernel_get_ucred_authid(pid_t pid);
int32_t kernel_set_ucred_authid(pid_t pid, uint64_t authid);
int32_t kernel_get_ucred_caps(pid_t pid, uint8_t caps[16]);
int32_t kernel_set_ucred_caps(pid_t pid, const uint8_t caps[16]);
intptr_t kernel_get_ucred_prison(int pid);
int32_t kernel_set_ucred_prison(int pid, intptr_t prison);
intptr_t kernel_get_proc_rootdir(pid_t pid);
int32_t kernel_set_proc_rootdir(pid_t pid, intptr_t vnode);
intptr_t kernel_get_proc_jaildir(pid_t pid);
int32_t kernel_set_proc_jaildir(pid_t pid, intptr_t vnode);
#endif
