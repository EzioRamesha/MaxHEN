/* Copyright (C) 2025-2026 MaxHEN / LightningMods
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

extern "C" {
#include <max/ucred.h>
#include <max/kernel_sdk.h>
}

#include <condition_variable>
#include <mutex>

namespace {
std::mutex g_auth_mutex;
std::condition_variable g_auth_cv;
uint32_t g_auth_depth = 0;
uintptr_t g_active_authid = 0;
uintptr_t g_saved_authid = 0;
} // namespace

extern "C" uintptr_t set_ucred_to_ptrace(void) {
  std::lock_guard<std::mutex> lock(g_auth_mutex);
  if (g_auth_depth > 0 && g_active_authid != PTRACE_AUTHID)
    return 0;
  return set_proc_authid(getpid(), PTRACE_AUTHID);
}

extern "C" bool max_auth_acquire(uintptr_t desired_authid) {
  if (desired_authid == 0)
    return false;
  std::unique_lock<std::mutex> lock(g_auth_mutex);
  g_auth_cv.wait(lock, [&]() {
    return g_auth_depth == 0 || g_active_authid == desired_authid;
  });
  if (g_auth_depth == 0) {
    const uintptr_t prev = set_proc_authid(getpid(), desired_authid);
    if (prev == 0)
      return false;
    g_saved_authid = prev;
    g_active_authid = desired_authid;
    g_auth_depth = 1;
    return true;
  }
  ++g_auth_depth;
  return true;
}

extern "C" void max_auth_release(void) {
  std::lock_guard<std::mutex> lock(g_auth_mutex);
  if (g_auth_depth == 0)
    return;
  --g_auth_depth;
  if (g_auth_depth == 0) {
    if (g_saved_authid != 0) {
      (void)set_proc_authid(getpid(), g_saved_authid);
      g_saved_authid = 0;
    }
    g_active_authid = 0;
    g_auth_cv.notify_all();
  }
}

extern "C" bool max_ptrace_auth_acquire(void) {
  return max_auth_acquire(PTRACE_AUTHID);
}

extern "C" void max_ptrace_auth_release(void) { max_auth_release(); }

extern "C" uintptr_t set_proc_authid(pid_t pid, uintptr_t new_authid) {
  if (pid <= 0)
    return 0;
  const uint64_t prev = kernel_get_ucred_authid(pid);
  if (prev == 0)
    return 0;
  if (kernel_set_ucred_authid(pid, static_cast<uint64_t>(new_authid)) != 0)
    return 0;
  return static_cast<uintptr_t>(prev);
}
