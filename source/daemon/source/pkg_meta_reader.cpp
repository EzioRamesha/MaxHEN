/* Copyright (C) 2026 MaxHEN
 *
 * Deep PkgMeta module implementation (PSF/SFO binary parser).
 */
#include "pkg_meta_reader.hpp"

#include <cstring>
#include <string.h>

namespace max::daemon {
namespace {

uint16_t rd_le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

} // namespace

SfoMetadata parse_sfo_bytes(const uint8_t *data, size_t len) {
  SfoMetadata meta{};
  if (!data || len < 20)
    return meta;
  if (data[0] != 0x00 || data[1] != 'P' || data[2] != 'S' || data[3] != 'F')
    return meta;

  const uint32_t key_table_off = rd_le32(data + 8);
  const uint32_t data_table_off = rd_le32(data + 12);
  const uint32_t entry_count = rd_le32(data + 16);
  if (key_table_off >= len || data_table_off > len || entry_count > 512)
    return meta;
  if (20u + static_cast<size_t>(entry_count) * 16u > len)
    return meta;

  for (uint32_t i = 0; i < entry_count; ++i) {
    const uint8_t *ent = data + 20u + static_cast<size_t>(i) * 16u;
    const uint16_t key_off = rd_le16(ent + 0);
    const uint16_t fmt = rd_le16(ent + 2);
    const uint32_t val_len = rd_le32(ent + 4);
    const uint32_t val_off = rd_le32(ent + 12);

    const size_t kpos = static_cast<size_t>(key_table_off) + key_off;
    if (kpos >= len)
      continue;
    size_t kend = kpos;
    while (kend < len && data[kend] != 0)
      ++kend;
    const std::string key(reinterpret_cast<const char *>(data + kpos),
                          kend - kpos);

    if (fmt == 0x0204 || fmt == 0x0004) { // UTF-8 string
      const size_t vpos = static_cast<size_t>(data_table_off) + val_off;
      if (vpos >= len)
        continue;
      const size_t max_n = (vpos + val_len <= len) ? val_len : (len - vpos);
      const size_t actual_n =
          strnlen(reinterpret_cast<const char *>(data + vpos), max_n);
      const std::string val(reinterpret_cast<const char *>(data + vpos),
                            actual_n);
      if (key == "TITLE")
        meta.title = val;
      else if (key == "TITLE_ID")
        meta.title_id = val;
      else if (key == "CONTENT_ID")
        meta.content_id = val;
      else if (key == "APP_VER" || (key == "VERSION" && meta.version.empty()))
        meta.version = val;
      else if (key == "CATEGORY")
        meta.category = val;
    }
  }
  meta.valid = true;
  return meta;
}

} // namespace max::daemon
