/* Copyright (C) 2026 MaxHEN */

#include <max/hotpatch.h>

#include <cstring>

bool max_x64_build_atomic_patch(
    uintptr_t target_address,
    const uint8_t current[MAX_X64_ATOMIC_PATCH_SIZE],
    uintptr_t destination,
    struct max_x64_atomic_patch *patch) {
  if (!current || !destination || !patch ||
      (target_address % MAX_X64_ATOMIC_PATCH_SIZE) != 0) {
    return false;
  }

  std::memcpy(patch->expected, current, MAX_X64_ATOMIC_PATCH_SIZE);
  std::memcpy(patch->desired, current, MAX_X64_ATOMIC_PATCH_SIZE);

  static constexpr uint8_t prefix[] = {0xff, 0x25, 0, 0, 0, 0};
  std::memcpy(patch->desired, prefix, sizeof(prefix));
  const uint64_t hook_address = destination;
  std::memcpy(patch->desired + sizeof(prefix), &hook_address,
              sizeof(hook_address));
  return true;
}

bool max_x64_build_restore_patch(
    uintptr_t target_address,
    const struct max_x64_atomic_patch *installed,
    struct max_x64_atomic_patch *restore) {
  if (!installed || !restore ||
      (target_address % MAX_X64_ATOMIC_PATCH_SIZE) != 0) {
    return false;
  }

  struct max_x64_atomic_patch inverse{};
  std::memcpy(inverse.expected, installed->desired,
              MAX_X64_ATOMIC_PATCH_SIZE);
  std::memcpy(inverse.desired, installed->expected,
              MAX_X64_ATOMIC_PATCH_SIZE);
  *restore = inverse;
  return true;
}
