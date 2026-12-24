/* Copyright (C) 2026 MaxHEN
 *
 * Micro-Overlay Backport Manager & Runtime unionfs Overlay:
 * - Extracts only param.json, eboot.bin, .prx/.sprx, and fakelib/ into
 *   /data/MaxHEN/backports/<TITLE_ID>/ (never copies 50-100 GB game assets)
 * - Runs Universal PS5 Backport Engine on the micro-overlay
 * - Dynamically mounts the micro-overlay (and fakelib/) over pfsmnt / sandbox
 *   common/lib at launch, and cleanly unmounts on game exit.
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::backport_overlay {

struct OverlayEntry {
  std::string title_id;
  std::string target_fw;
  std::string source_path;
  bool enabled = true;
  bool has_fakelib = false;
  uint32_t binaries_patched = 0;
  uint64_t total_bytes = 0;
};

struct OverlayCreateOptions {
  std::string source_path; // folder or .ffpkg/.ffpfsc/.exfat/.ffpfs image
  std::string title_id;    // optional; auto-detected from param.json if empty
  std::string target_fw;   // "auto", "11.40", "7.61", etc.
  uint32_t host_fw_ver = 0;
};

struct OverlayCreateResult {
  bool ok = false;
  OverlayEntry entry{};
  std::string error;
};

constexpr const char *kOverlaysRoot = "/data/MaxHEN/backports";

OverlayCreateResult create_backport_overlay(const OverlayCreateOptions &opts);
OverlayCreateResult capture_mounted_backport_overlay(const std::string &title_id,
                                                   const std::string &target_fw,
                                                   uint32_t host_fw_ver);
std::vector<OverlayEntry> list_backport_overlays();
bool set_backport_overlay_enabled(const std::string &title_id, bool enabled);
bool delete_backport_overlay(const std::string &title_id);

bool start() noexcept;
void stop() noexcept;
void notify_app_launching(const std::string &title_id) noexcept;
void notify_app_exited(const std::string &title_id) noexcept;

} // namespace max::daemon::backport_overlay
