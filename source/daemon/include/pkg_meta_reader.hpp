/* Copyright (C) 2026 MaxHEN
 *
 * Deep PkgMeta module: binary PSF/SFO parser for PKG and installed game metadata.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace max::daemon {

struct SfoMetadata {
  std::string title;
  std::string title_id;
  std::string content_id;
  std::string version;
  std::string category;
  bool valid = false;
};

SfoMetadata parse_sfo_bytes(const uint8_t *data, size_t len);

} // namespace max::daemon
