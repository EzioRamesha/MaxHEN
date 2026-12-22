// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/ps4/system/credentials.h"

#include <ps4/kernel.h>
#include <inttypes.h>
#include <grp.h>
#include <sys/param.h>
#include <unistd.h>

/* authid required by SYS_ptrace on PS4; from ps4-payload-sdk libc/ptrace.c
 * which wraps every ptrace syscall with this authid (SCE_AUTHID_SYSCORE=0x7).
 * SCE_AUTHID_COREDUMP=0x6 is for SYS_mdbg_call, not SYS_ptrace. */
#define PBS_SCE_AUTHID_PTRACE UINT64_C(0x3800000000000007)

static int elevated;
static int dirty;   /* identity differs from the backup; restore still owed */
static int have_backup;
static uid_t saved_uid, saved_ruid, saved_svuid;
static gid_t saved_rgid, saved_svgid;
static gid_t saved_groups[NGROUPS_MAX];
static int saved_ngroups;
static intptr_t saved_prison, saved_rootdir, saved_jaildir;
static uint64_t saved_authid;
static uint8_t saved_caps[16];

int pbs_ps4_cred_elevate(FILE *log) {
  const pid_t pid = getpid();
  if (elevated) return 0;
  if (!have_backup) {
    saved_uid = getuid();
    saved_ruid = getuid();
    saved_svuid = getuid();
    saved_rgid = getgid();
    saved_svgid = getgid();
    saved_ngroups = getgroups(NGROUPS_MAX, saved_groups);
    saved_authid = kernel_get_ucred_authid(pid);
    kernel_get_ucred_caps(pid, saved_caps);
    saved_prison = kernel_get_ucred_prison(pid);
    saved_rootdir = kernel_get_proc_rootdir(pid);
    saved_jaildir = kernel_get_proc_jaildir(pid);
    have_backup = 1;
  }
  if (log)
    fprintf(log,
            "cred: elevate pid=%d uid=%u gid=%u prison=%p rootdir=%p jaildir=%p\n",
            (int)pid, (unsigned)saved_uid, (unsigned)saved_rgid,
            (void *)saved_prison, (void *)saved_rootdir, (void *)saved_jaildir);
  if (log)
    fprintf(log,
            "cred: loader authid=%016" PRIx64 " caps=%02x%02x%02x%02x"
            "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x\n",
            saved_authid,
            saved_caps[0], saved_caps[1], saved_caps[2], saved_caps[3],
            saved_caps[4], saved_caps[5], saved_caps[6], saved_caps[7],
            saved_caps[8], saved_caps[9], saved_caps[10], saved_caps[11],
            saved_caps[12], saved_caps[13], saved_caps[14], saved_caps[15]);
  static const uint8_t privcaps[16] = {
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,
    0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff
  };
  /* From the first setter on, the identity no longer matches the backup.
   * Record that before touching anything so a failure part-way leaves a
   * restore pending instead of a silently half-adopted process. */
  dirty = 1;
  int failures = 0;
  failures += kernel_set_ucred_uid(pid, 0) != 0;
  failures += kernel_set_ucred_ruid(pid, 0) != 0;
  failures += kernel_set_ucred_svuid(pid, 0) != 0;
  failures += kernel_set_ucred_rgid(pid, 0) != 0;
  failures += kernel_set_ucred_svgid(pid, 0) != 0;
  const gid_t root_group = 0;
  failures += saved_ngroups < 0 || setgroups(1, &root_group) != 0;
  /* PS4 ptrace-class syscalls check the caller's authid against SYSCORE, so
   * adopt it together with full privcaps before PT_ATTACH; cred_restore puts
   * the loader's original authid and caps back. */
  failures += kernel_set_ucred_authid(pid, PBS_SCE_AUTHID_PTRACE) != 0;
  failures += kernel_set_ucred_caps(pid, privcaps) != 0;
  if (KERNEL_ADDRESS_PRISON0)
    failures += kernel_set_ucred_prison(pid, KERNEL_ADDRESS_PRISON0) != 0;
  if (KERNEL_ADDRESS_ROOTVNODE) {
    failures += kernel_set_proc_rootdir(pid, KERNEL_ADDRESS_ROOTVNODE) != 0;
    failures += kernel_set_proc_jaildir(pid, KERNEL_ADDRESS_ROOTVNODE) != 0;
  }
  if (failures) {
    if (log)
      fprintf(log, "cred: elevate incomplete failures=%d; rolling back\n",
              failures);
    /* Undo whatever did apply. If the rollback also fails, dirty stays set so
     * the next elevate/restore call retries it instead of reporting success
     * with SYSCORE (or a partial identity) still installed. */
    if (pbs_ps4_cred_restore(log) && log)
      fprintf(log, "cred: rollback incomplete; identity change stays pending\n");
    return -1;
  }
  gid_t groups[NGROUPS_MAX];
  const int ngroups = getgroups(NGROUPS_MAX, groups);
  if (log)
    fprintf(log,
            "cred: adopted uid=%u gid=%u groups=%d group0=%u prison=%p rootdir=%p jaildir=%p\n",
            (unsigned)getuid(), (unsigned)getgid(), ngroups,
            (unsigned)(ngroups > 0 ? groups[0] : (gid_t)-1),
            (void *)kernel_get_ucred_prison(pid),
            (void *)kernel_get_proc_rootdir(pid),
            (void *)kernel_get_proc_jaildir(pid));
  elevated = 1;
  if (log) fprintf(log, "cred: ptrace identity adopted\n");
  return 0;
}

int pbs_ps4_cred_restore(FILE *log) {
  if (!dirty || !have_backup) return 0;
  const pid_t pid = getpid();
  int failures = 0;
  failures += kernel_set_ucred_uid(pid, saved_uid) != 0;
  failures += kernel_set_ucred_ruid(pid, saved_ruid) != 0;
  failures += kernel_set_ucred_svuid(pid, saved_svuid) != 0;
  failures += kernel_set_ucred_rgid(pid, saved_rgid) != 0;
  failures += kernel_set_ucred_svgid(pid, saved_svgid) != 0;
  if (saved_ngroups >= 0)
    failures += setgroups(saved_ngroups, saved_groups) != 0;
  if (saved_authid)
    failures += kernel_set_ucred_authid(pid, saved_authid) != 0;
  failures += kernel_set_ucred_caps(pid, saved_caps) != 0;
  if (saved_prison)
    failures += kernel_set_ucred_prison(pid, saved_prison) != 0;
  if (saved_rootdir) failures += kernel_set_proc_rootdir(pid, saved_rootdir) != 0;
  if (saved_jaildir) failures += kernel_set_proc_jaildir(pid, saved_jaildir) != 0;
  /* A partial rollback keeps the change pending so the caller can retry. */
  elevated = 0;
  dirty = failures ? 1 : 0;
  if (log)
    fprintf(log, "cred: restore failures=%d%s\n", failures,
            failures ? " (still pending)" : "");
  return failures ? -1 : 0;
}
