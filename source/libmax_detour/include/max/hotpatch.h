/* Copyright (C) 2026 MaxHEN */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_X64_ABSOLUTE_JUMP_SIZE 14u
#define MAX_X64_ATOMIC_PATCH_SIZE 16u

struct max_x64_atomic_patch {
  uint8_t expected[MAX_X64_ATOMIC_PATCH_SIZE];
  uint8_t desired[MAX_X64_ATOMIC_PATCH_SIZE];
};

/*
 * Build an aligned 16-byte compare/exchange image for:
 *   jmp qword ptr [rip+0]; dq destination
 * Bytes 14..15 are preserved from the original function.
 */
bool max_x64_build_atomic_patch(
    uintptr_t target_address,
    const uint8_t current[MAX_X64_ATOMIC_PATCH_SIZE],
    uintptr_t destination,
    struct max_x64_atomic_patch *patch);

/*
 * Build the inverse 16-byte compare/exchange image that atomically restores
 * `installed->expected` only if `installed->desired` is still present.
 */
bool max_x64_build_restore_patch(
    uintptr_t target_address,
    const struct max_x64_atomic_patch *installed,
    struct max_x64_atomic_patch *restore);

#ifdef __cplusplus
}
#endif
