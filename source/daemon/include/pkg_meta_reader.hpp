/* Copyright (C) 2026 MaxHEN
 *
 * Deep PkgMeta module: binary PSF/SFO parser for PKG and installed game metadata.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon {

struct SfoMetadata {
  std::string title;
  std::string title_id;
  std::string content_id;
  std::string version;
  std::string category;
  std::string sdk_version;
  std::string required_fw;
  bool valid = false;
};

struct EntryTitleInfo {
  std::string title;
  bool has_icon = false;
};

struct PkgContainerEntry {
  uint32_t id = 0;
  std::string name;
  uint64_t offset = 0;
  uint64_t size = 0;
};

struct PkgContainerInfo {
  bool valid = false;
  uint64_t file_size = 0;
  std::string title;
  std::string title_id;
  std::string content_id;
  std::string version;
  std::string category;
  std::string sdk_version;
  std::string required_fw;
  bool has_icon = false;
  uint64_t icon_off = 0;
  uint64_t icon_size = 0;
  std::vector<PkgContainerEntry> entries;
};

SfoMetadata parse_sfo_bytes(const uint8_t *data, size_t len);
SfoMetadata parse_param_json_bytes(const uint8_t *data, size_t len);
SfoMetadata read_pkg_metadata_any(const std::string &pkg_path);
PkgContainerInfo inspect_pkg_container(const std::string &pkg_path);
bool extract_pkg_icon_png(const std::string &pkg_path,
                          std::vector<uint8_t> &out_png);
EntryTitleInfo resolve_entry_title_info(const std::string &abs_path,
                                        bool is_dir);

} // namespace max::daemon
