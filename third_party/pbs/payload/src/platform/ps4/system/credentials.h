// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdio.h>

#ifdef PBS_PS4
/* Adopt the privileged ptrace identity on the payload's own process so that
 * PT_ATTACH is accepted: uid/ruid/svuid/rgid/svgid = 0, supplementary group
 * list reset to {0}, prison0 and rootvnode for proc rootdir/jaildir, authid
 * set to SCE_AUTHID_SYSCORE (0x3800000000000007) and caps to 0xff×16.
 * ps4-payload-sdk libc/ptrace.c wraps every SYS_ptrace call with SYSCORE;
 * note SCE_AUTHID_COREDUMP (0x6) is for SYS_mdbg_call, not SYS_ptrace.
 * Idempotent; logs one line per attempt when log is not NULL. */
int pbs_ps4_cred_elevate(FILE *log);
/* Put the original identity back; safe to call when nothing was changed. */
int pbs_ps4_cred_restore(FILE *log);
#else
static inline int pbs_ps4_cred_elevate(FILE *log) { (void)log; return 0; }
static inline int pbs_ps4_cred_restore(FILE *log) { (void)log; return 0; }
#endif
