// SPDX-License-Identifier: GPL-3.0-or-later
/* Host-only identity simulation for pbs_ps4_cred_elevate / _restore.
 *
 * The kernel setters are replaced by an in-process identity so a failure in
 * the middle of the adoption can be observed directly: what matters is not the
 * return code but whether the authid and caps were actually put back.
 *
 *   partial-adoption  caps setter fails -> elevate reports failure, authid is
 *                     restored to the loader value, and a later elevate still
 *                     adopts the full identity
 *   rollback-retry    the rollback itself fails once -> restore reports
 *                     failure, keeps the change pending, and a second restore
 *                     completes it
 */
#include "platform/ps4/system/credentials.h"

#include <assert.h>
#include <grp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <unistd.h>

#define LOADER_AUTHID UINT64_C(0x3801000000000013)
#define SYSCORE_AUTHID UINT64_C(0x3800000000000007)

static const uint8_t loader_caps[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66,
                                        0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc,
                                        0xdd, 0xee, 0x01, 0x02};

static uint64_t authid = LOADER_AUTHID;
static uint8_t caps[16];
static intptr_t prison = 0x1000, rootdir = 0x2000, jaildir = 0x3000;
static unsigned set_calls;

/* Failure injection: fail the next N calls of one setter. */
static unsigned fail_caps_sets, fail_authid_sets;

const intptr_t KERNEL_ADDRESS_PRISON0 = 0x5555;
const intptr_t KERNEL_ADDRESS_ROOTVNODE = 0x6666;

int32_t kernel_set_ucred_uid(pid_t pid, uid_t uid) { (void)pid; (void)uid; ++set_calls; return 0; }
int32_t kernel_set_ucred_ruid(pid_t pid, uid_t uid) { (void)pid; (void)uid; ++set_calls; return 0; }
int32_t kernel_set_ucred_svuid(pid_t pid, uid_t uid) { (void)pid; (void)uid; ++set_calls; return 0; }
int32_t kernel_set_ucred_rgid(pid_t pid, gid_t gid) { (void)pid; (void)gid; ++set_calls; return 0; }
int32_t kernel_set_ucred_svgid(pid_t pid, gid_t gid) { (void)pid; (void)gid; ++set_calls; return 0; }

uint64_t kernel_get_ucred_authid(pid_t pid) { (void)pid; return authid; }
int32_t kernel_set_ucred_authid(pid_t pid, uint64_t value) {
  (void)pid;
  ++set_calls;
  if (fail_authid_sets) { --fail_authid_sets; return -1; }
  authid = value;
  return 0;
}
int32_t kernel_get_ucred_caps(pid_t pid, uint8_t out[16]) {
  (void)pid;
  memcpy(out, caps, 16);
  return 0;
}
int32_t kernel_set_ucred_caps(pid_t pid, const uint8_t value[16]) {
  (void)pid;
  ++set_calls;
  if (fail_caps_sets) { --fail_caps_sets; return -1; }
  memcpy(caps, value, 16);
  return 0;
}
intptr_t kernel_get_ucred_prison(int pid) { (void)pid; return prison; }
int32_t kernel_set_ucred_prison(int pid, intptr_t value) {
  (void)pid;
  ++set_calls;
  prison = value;
  return 0;
}
intptr_t kernel_get_proc_rootdir(pid_t pid) { (void)pid; return rootdir; }
int32_t kernel_set_proc_rootdir(pid_t pid, intptr_t value) {
  (void)pid;
  ++set_calls;
  rootdir = value;
  return 0;
}
intptr_t kernel_get_proc_jaildir(pid_t pid) { (void)pid; return jaildir; }
int32_t kernel_set_proc_jaildir(pid_t pid, intptr_t value) {
  (void)pid;
  ++set_calls;
  jaildir = value;
  return 0;
}

/* Group list: the payload resets it to {0} and must put it back. */
static int group_count;
int getgroups(int size, gid_t list[]) {
  if (size < group_count) return -1;
  for (int i = 0; i < group_count; ++i) list[i] = (gid_t)(100 + i);
  return group_count;
}
int setgroups(size_t size, const gid_t *list) {
  (void)list;
  group_count = (int)size;
  return 0;
}

static void reset(void) {
  authid = LOADER_AUTHID;
  memcpy(caps, loader_caps, 16);
  prison = 0x1000; rootdir = 0x2000; jaildir = 0x3000;
  group_count = 2;
  set_calls = 0;
  fail_caps_sets = fail_authid_sets = 0;
}

static int is_loader_identity(void) {
  return authid == LOADER_AUTHID && !memcmp(caps, loader_caps, 16) &&
         prison == 0x1000 && rootdir == 0x2000 && jaildir == 0x3000;
}

static void partial_adoption(void) {
  reset();
  fail_caps_sets = 1;
  assert(pbs_ps4_cred_elevate(NULL) != 0);
  /* The authid was installed before the caps setter failed; it must be gone. */
  assert(authid == LOADER_AUTHID);
  assert(!memcmp(caps, loader_caps, 16));
  assert(is_loader_identity());

  /* A failed adoption must not block the next one. */
  assert(pbs_ps4_cred_elevate(NULL) == 0);
  assert(authid == SYSCORE_AUTHID);
  for (int i = 0; i < 16; ++i) assert(caps[i] == 0xff);
  assert(prison == KERNEL_ADDRESS_PRISON0);
  assert(rootdir == KERNEL_ADDRESS_ROOTVNODE);
  assert(jaildir == KERNEL_ADDRESS_ROOTVNODE);

  assert(pbs_ps4_cred_restore(NULL) == 0);
  assert(is_loader_identity());
  printf("credentials: failed adoption rolls back authid and caps\n");
}

static void rollback_retry(void) {
  reset();
  assert(pbs_ps4_cred_elevate(NULL) == 0);
  assert(authid == SYSCORE_AUTHID);

  fail_authid_sets = 1;
  assert(pbs_ps4_cred_restore(NULL) != 0);
  assert(authid == SYSCORE_AUTHID);   /* the failing setter left it behind */

  /* The pending change stays owed: the next restore finishes the job. */
  assert(pbs_ps4_cred_restore(NULL) == 0);
  assert(is_loader_identity());
  /* And nothing is owed afterwards. */
  assert(pbs_ps4_cred_restore(NULL) == 0);
  printf("credentials: incomplete rollback is retried and completes\n");
}

static void re_adopt_after_failed_rollback(void) {
  reset();
  assert(pbs_ps4_cred_elevate(NULL) == 0);
  fail_authid_sets = 1;
  assert(pbs_ps4_cred_restore(NULL) != 0);
  /* Not "already elevated": a pending rollback must not short-circuit. */
  assert(pbs_ps4_cred_elevate(NULL) == 0);
  assert(authid == SYSCORE_AUTHID);
  for (int i = 0; i < 16; ++i) assert(caps[i] == 0xff);
  printf("credentials: elevate re-applies after a failed rollback\n");
}

int main(void) {
  partial_adoption();
  rollback_retry();
  re_adopt_after_failed_rollback();
  return 0;
}
