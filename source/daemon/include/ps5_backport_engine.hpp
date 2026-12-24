/* Copyright (C) 2026 MaxHEN
 *
 * Universal PS5 Backport Engine:
 * - Parses raw ELF64 and unencrypted PS5/PS4 FSELF binaries
 * - Locates PT_SCE_PROCPARAM (0x61000001), PT_SCE_MODULE_PARAM (0x61000002),
 *   and .sceversion trailers
 * - Downgrades PS4/PS5 SDK versions to target firmware levels
 * - Aligns sce_sys/param.json (sdkVersion & requiredSystemSoftwareVersion)
 * - Supports in-place folder backporting (with .bak backups) and PKG Maker
 *   integration.
 */
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::backport {

struct BackportTarget {
  std::string label;        // e.g. "11.40"
  uint32_t ps5_sdk = 0;     // e.g. 0x11400005
  uint32_t ps4_sdk = 0;     // e.g. 0x12600001
  uint32_t fw_packed = 0;   // e.g. 0x11400000
  std::string param_fw_hex; // e.g. "0x11400000"
  std::string param_sdk_hex;// e.g. "0x11400005"
};

struct BinaryBackportInfo {
  std::string format;       // "elf", "ps5_fself", "ps4_fself", "encrypted_self", "unknown"
  bool has_proc_param = false;
  bool has_module_param = false;
  bool has_sceversion = false;
  uint32_t ps4_sdk = 0;
  uint32_t ps5_sdk = 0;
  uint64_t sceversion_sdk = 0;
};

struct BackportInspectResult {
  bool ok = false;
  std::string path;
  std::string title_id;
  std::string content_id;
  std::string param_req_fw;
  std::string param_sdk_ver;
  bool has_fakelib = false;
  uint32_t total_binaries = 0;
  uint32_t patchable_binaries = 0;
  uint32_t encrypted_binaries = 0;
  uint32_t max_ps5_sdk = 0;
  uint32_t max_ps4_sdk = 0;
  std::string eboot_format;
  std::string error;
};

struct BackportRunOptions {
  std::string game_dir;
  std::string target_fw;    // e.g. "11.40", "7.61", "0x11400005", or "auto"
  uint32_t host_fw_ver = 0; // e.g. 0x1140 for "auto" resolution
  bool create_backups = true;
  bool patch_param_json = true;
};

struct BackportRunResult {
  bool ok = false;
  std::string target_label;
  uint32_t target_ps5_sdk = 0;
  uint32_t binaries_scanned = 0;
  uint32_t binaries_patched = 0;
  uint32_t binaries_skipped = 0;
  uint32_t binaries_encrypted = 0;
  bool param_json_patched = false;
  std::vector<std::string> patched_files;
  std::string error;
};

bool resolve_backport_target(const std::string &spec, uint32_t host_fw_ver,
                             BackportTarget &out);

bool inspect_ps5_binary(const uint8_t *data, size_t len,
                        BinaryBackportInfo &out);

bool patch_ps5_binary_sdk(std::vector<uint8_t> &buf,
                          const BackportTarget &target,
                          bool &modified_out,
                          BinaryBackportInfo *info_out = nullptr);

bool patch_param_json_bytes(std::vector<uint8_t> &json_bytes,
                            const BackportTarget &target,
                            bool &modified_out);

BackportInspectResult inspect_game_backport(const std::string &game_dir);

BackportRunResult backport_game_folder(const BackportRunOptions &opts);

bool restore_game_backport(const std::string &game_dir, uint32_t &restored_out,
                           std::string &err_out);

bool apply_bps_patch(const std::vector<uint8_t> &src,
                     const std::vector<uint8_t> &patch,
                     std::vector<uint8_t> &dst_out,
                     std::string &err_out);

std::string format_sdk_hex(uint32_t v);

} // namespace max::daemon::backport
