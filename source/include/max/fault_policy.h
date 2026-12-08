/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Shared async-signal-safe fault-handler state machine for daemon and util.
 *
 * Returning from a synchronous fatal signal handler (SIGSEGV/SIGBUS/SIGILL)
 * resumes execution at the faulting instruction and causes an infinite crash
 * loop. This helper guarantees:
 *   1. Enabled/disabled transitions are atomic and async-signal-safe.
 *   2. Once a fault enters handling (or when disabled), re-entrant or disabled
 *      faults immediately take the fast-exit path (128 + sig) instead of
 *      returning to the faulting instruction or recursing into cleanup.
 *   3. One-shot cleanup callbacks are cleared BEFORE invocation so a secondary
 *      fault inside cleanup cannot infinitely recurse.
 */
#pragma once

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*max_fault_cleanup_fn)(void);

typedef struct max_fault_state {
  sig_atomic_t enabled;
  max_fault_cleanup_fn cleanup;
} max_fault_state_t;

#define MAX_FAULT_STATE_INIT {1, NULL}

static inline void max_fault_state_init(max_fault_state_t *state,
                                          max_fault_cleanup_fn cleanup) {
  if (!state)
    return;
  __atomic_store_n(&state->cleanup, cleanup, __ATOMIC_RELEASE);
  __atomic_store_n(&state->enabled, 1, __ATOMIC_RELEASE);
}

static inline void max_fault_state_set_enabled(max_fault_state_t *state,
                                                 bool enabled) {
  if (!state)
    return;
  __atomic_store_n(&state->enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
}

static inline bool max_fault_state_is_enabled(
    const max_fault_state_t *state) {
  if (!state)
    return false;
  return __atomic_load_n(&state->enabled, __ATOMIC_ACQUIRE) != 0;
}

/**
 * Atomically claim fault handling on entry to a signal handler.
 * Returns true for the first enabled fault (disarming subsequent/re-entrant
 * faults); returns false when disabled or already handling a fault, in which
 * case the caller MUST terminate directly (e.g. _exit(128 + sig)) and NEVER
 * return to the faulting instruction.
 */
static inline bool max_fault_state_begin_fault(max_fault_state_t *state) {
  if (!state)
    return false;
  return __atomic_exchange_n(&state->enabled, 0, __ATOMIC_ACQ_REL) != 0;
}

/**
 * Atomically take and clear the registered cleanup callback before running it.
 * Ensures a secondary fault inside cleanup cannot invoke cleanup a second time.
 */
static inline max_fault_cleanup_fn max_fault_state_take_cleanup(
    max_fault_state_t *state) {
  if (!state)
    return NULL;
  return __atomic_exchange_n(&state->cleanup, (max_fault_cleanup_fn)NULL,
                             __ATOMIC_ACQ_REL);
}

static inline int max_fault_exit_code(int signo) {
  return (signo > 0 && signo < 128) ? (128 + signo) : 128;
}

/** Catchable synchronous/fatal crash signals (never signal 0 or SIGKILL). */
static inline size_t max_fault_fatal_signals(int *out, size_t capacity) {
  static const int kSignals[] = {
      SIGILL,
#ifdef SIGTRAP
      SIGTRAP,
#endif
      SIGABRT,
#ifdef SIGEMT
      SIGEMT,
#endif
      SIGFPE,
      SIGBUS,
      SIGSEGV,
#ifdef SIGSYS
      SIGSYS,
#endif
  };
  const size_t count = sizeof(kSignals) / sizeof(kSignals[0]);
  if (!out || capacity == 0)
    return count;
  const size_t n = count < capacity ? count : capacity;
  for (size_t i = 0; i < n; ++i)
    out[i] = kSignals[i];
  return n;
}

#ifdef __cplusplus
}
#endif
