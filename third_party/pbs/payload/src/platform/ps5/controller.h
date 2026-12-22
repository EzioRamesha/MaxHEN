// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#ifndef PBS_PS5_CONTROLLER
#define PBS_PS5_CONTROLLER 1
#endif

#if PBS_PS5_CONTROLLER != 0 && PBS_PS5_CONTROLLER != 1
#error "PBS_PS5_CONTROLLER must be 0 or 1"
#endif

/* Registration breaker. A marker file is on disk while the virtual pad is
 * being registered (libScePad load, scePadInit, privilege, AddDevice) and is
 * removed when that ends, successfully or not. If it is still there at the
 * next launch, the payload or the whole console died during registration:
 * the controller stays off until the user asks for it again. */
#ifndef PBS_CONTROLLER_PENDING
#define PBS_CONTROLLER_PENDING "/data/pbs/controller.pending"
#endif

#if PBS_PS5_CONTROLLER
void pbs_ps5_controller_configure(void);
/* Load and initialize libScePad once, before the capture attaches to
 * SceRemotePlay: scePadInit contends with an active capture session. Covered
 * by the registration breaker. A failure disables the controller for the run;
 * a later viewer connect never initializes the library. 0 on success. */
int pbs_ps5_controller_prepare(void);
/* 1 when a previous run died while registering the controller. */
int pbs_ps5_controller_registration_crashed(void);
/* Forget a previous crash; the next registration is attempted again. */
void pbs_ps5_controller_clear_crash(void);
#else
static inline void pbs_ps5_controller_configure(void) {
  /* The common HTTP routes report unsupported without a configured backend. */
}
static inline int pbs_ps5_controller_prepare(void) { return -1; }
static inline int pbs_ps5_controller_registration_crashed(void) { return 0; }
static inline void pbs_ps5_controller_clear_crash(void) {}
#endif
