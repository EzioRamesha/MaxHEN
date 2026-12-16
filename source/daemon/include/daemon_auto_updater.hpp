/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * One-step GitHub release auto-updater: pulls latest release metadata from
 * GitHub, downloads & verifies MaxHEN.elf, syncs Payload Manager copies,
 * and optionally applies/relaunches via :9021 elfldr.
 */
#pragma once

#include <string>

namespace max::daemon::auto_updater {

struct AutoUpdateConfig {
  bool enabled = false;
  bool auto_apply = true;
};

AutoUpdateConfig load_config();
bool save_config(const AutoUpdateConfig &cfg);

// Pulls latest release from GitHub, downloads & syncs if newer (or force=true),
// and applies via :9021 if apply_now=true. Writes JSON summary to out_json.
bool run_auto_update(bool apply_now, bool force, std::string &out_json);

// Spawns a detached boot check thread (waits 25s for network + util) when
// auto_update.cfg has enabled=1.
void start_boot_check_if_enabled();

} // namespace max::daemon::auto_updater
