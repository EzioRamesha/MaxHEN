// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdio.h>

/* On PS4 14.x the payload SDK's KERNEL_ADDRESS_COPYIN points at a
 * kernel-to-user copy helper, so kernel_copyin() silently copies in the wrong
 * direction: the kernel is never written and the caller's source buffer is
 * overwritten instead. Every kernel patch then verifies against its own
 * clobbered expectation and reports success while changing nothing.
 *
 * This locates the real copyin next to the SDK's copyout entry (prologue
 * push rbp; mov rbp,rsp; mov r10,rsi; add r10,rdx; cmp r10,rsp) and repoints
 * the SDK global before the first kernel write. Idempotent; logs once. */
int pbs_ps4_kernel_write_init(FILE *log);

/* Nonzero when kernel_copyin writes in the correct direction. Used as a guard
 * before trusting a "patch applied" readback. */
int pbs_ps4_kernel_write_ready(void);
