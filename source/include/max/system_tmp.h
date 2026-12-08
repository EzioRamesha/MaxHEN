/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Shared /system_tmp namespace for MaxHEN runtime state.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#if defined(MAX_HOST_TEST)
#define MAX_SYSTEM_TMP_ROOT "/tmp/maxhen"
#else
#define MAX_SYSTEM_TMP_ROOT "/system_tmp/maxhen"
#endif

#define MAX_SYSTEM_TMP_IPC_ROOT MAX_SYSTEM_TMP_ROOT "/ipc"
#define MAX_SYSTEM_TMP_READY_ROOT MAX_SYSTEM_TMP_ROOT "/ready"
#define MAX_SYSTEM_TMP_PID_ROOT MAX_SYSTEM_TMP_ROOT "/pid"

#define MAX_SYSTEM_TMP_CRIT_SOCKET MAX_SYSTEM_TMP_IPC_ROOT "/crit_service"
#define MAX_SYSTEM_TMP_UTIL_SOCKET MAX_SYSTEM_TMP_IPC_ROOT "/util_service"
#define MAX_SYSTEM_TMP_PLUGIN_SOCKET MAX_SYSTEM_TMP_IPC_ROOT "/plugin_service"
#define MAX_SYSTEM_TMP_SHELLUI_PLUGIN_SOCKET                                  \
  MAX_SYSTEM_TMP_IPC_ROOT "/shellui_plugin_bridge"

#define MAX_SYSTEM_TMP_ELFLDR_STATE                                      \
  MAX_SYSTEM_TMP_PID_ROOT "/max_elfldr_9020.PID"
#define MAX_SYSTEM_TMP_ELFLDR_BUSY                                       \
  MAX_SYSTEM_TMP_PID_ROOT "/max_elfldr_9020.busy"
#define MAX_SYSTEM_TMP_APP_LAUNCHED MAX_SYSTEM_TMP_ROOT "/app_launched"
#define MAX_SYSTEM_TMP_PATCH_PLUGIN MAX_SYSTEM_TMP_ROOT "/patch_plugin"
#define MAX_SYSTEM_TMP_FPS_SAMPLE MAX_SYSTEM_TMP_ROOT "/fps_sample"
#define MAX_SYSTEM_TMP_SETTINGS_SNAPSHOT                                 \
  MAX_SYSTEM_TMP_ROOT "/settings_snapshot"
#define MAX_SYSTEM_TMP_RUNTIME_BIN_MANIFEST                              \
  MAX_SYSTEM_TMP_ROOT "/runtime_bins.manifest"

static inline bool max_system_tmp_pid_path(char *out, size_t out_sz,
                                             const char *key) {
  if (!out || out_sz == 0) {
    return false;
  }
  int n = snprintf(out, out_sz, "%s/%s.PID", MAX_SYSTEM_TMP_PID_ROOT,
                   key ? key : "");
  return n > 0 && (size_t)n < out_sz;
}
