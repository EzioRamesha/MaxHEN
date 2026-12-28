/* Copyright (C) 2026 MaxHEN
 *
 * Deep PkgMeta module implementation (PSF/SFO binary parser).
 */
#include "pkg_meta_reader.hpp"
#include "max_cjson.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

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

std::string format_ps_fw_hex(uint32_t ver) {
  if (ver == 0)
    return "";
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%x.%02x", (ver >> 24) & 0xFFu,
                (ver >> 16) & 0xFFu);
  return std::string(buf);
}

std::string format_ps_fw_str(const std::string &s) {
  if (s.rfind("0x", 0) != 0 && s.rfind("0X", 0) != 0)
    return s;
  const uint64_t v = std::strtoull(s.c_str(), nullptr, 16);
  if (v == 0)
    return s;
  // PS5 param.json uses 64-bit hex (e.g. 0x1300000000000000 -> 13.00) or 32-bit (0x04500000 -> 4.50).
  const uint32_t hi = (v > 0xFFFFFFFFULL)
                          ? static_cast<uint32_t>(v >> 32)
                          : static_cast<uint32_t>(v);
  const std::string formatted = format_ps_fw_hex(hi);
  return formatted.empty() ? s : formatted;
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
      else if (key == "PUBTOOLINFO") {
        const size_t pos = val.find("sdk_ver=");
        if (pos != std::string::npos) {
          const uint32_t sv = static_cast<uint32_t>(
              std::strtoul(val.c_str() + pos + 8, nullptr, 16));
          meta.sdk_version = format_ps_fw_hex(sv);
        }
      }
    } else if (fmt == 0x0404) { // uint32
      const size_t vpos = static_cast<size_t>(data_table_off) + val_off;
      if (vpos + 4 <= len && val_len >= 4 && key == "SYSTEM_VER") {
        meta.required_fw = format_ps_fw_hex(rd_le32(data + vpos));
      }
    }
  }
  meta.valid = true;
  return meta;
}

namespace {

uint32_t rd_be32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

bool read_at_exact(int fd, uint64_t off, void *buf, size_t len) {
  auto *dst = static_cast<uint8_t *>(buf);
  size_t done = 0;
  while (done < len) {
    const ssize_t n = ::pread(fd, dst + done, len - done,
                              static_cast<off_t>(off + done));
    if (n <= 0)
      return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

struct PkgLocatedEntries {
  uint64_t param_off = 0;
  uint32_t param_size = 0;
  bool param_is_json = false;
  uint64_t icon_off = 0;
  uint32_t icon_size = 0;
  std::string header_cid;
  std::vector<PkgContainerEntry> entries;
};

const char *pkg_entry_label(uint32_t id) {
  switch (id) {
  case 0x1000u: return "param.sfo";
  case 0x1001u: return "playgo-chunk.dat";
  case 0x1002u: return "playgo-chunk.sha";
  case 0x1003u: return "playgo-manifest.xml";
  case 0x1004u: return "pronunciation.xml";
  case 0x1005u: return "pronunciation.sig";
  case 0x1006u: return "pic1.png";
  case 0x1007u: return "pubtoolinfo.dat";
  case 0x1008u: return "app_playgo-chunk.dat";
  case 0x1200u: return "icon0.png";
  case 0x1220u: return "pic0.png";
  case 0x1240u: return "snd0.at9";
  case 0x1260u: return "changeinfo.xml";
  case 0x1280u: return "icon0.dds";
  case 0x2000u: return "param.json";
  case 0x2010u: return "playgo-hash-table.dat";
  case 0x2011u: return "playgo-ficm.dat";
  case 0x3000u: return "playgo-scenario.json";
  default: return nullptr;
  }
}

bool locate_pkg_entries(int fd, uint64_t file_size, PkgLocatedEntries &out) {
  uint8_t hdr[0x438]{};
  if (file_size < sizeof(hdr) || !read_at_exact(fd, 0, hdr, sizeof(hdr)))
    return false;
  uint64_t cont_off = 0;
  const uint32_t magic = rd_be32(hdr);
  if (magic == 0x7f464948u) { // FIH
    cont_off = static_cast<uint64_t>(rd_le32(hdr + 0x58)) |
               (static_cast<uint64_t>(rd_le32(hdr + 0x5c)) << 32);
  } else if (magic == 0x7f4c4948u) { // LIH
    cont_off = static_cast<uint64_t>(rd_le32(hdr + 0x30)) |
               (static_cast<uint64_t>(rd_le32(hdr + 0x34)) << 32);
  } else if (magic != 0x7f434e54u) { // CNT
    return false;
  }
  if (cont_off > 0) {
    if (cont_off + sizeof(hdr) > file_size ||
        !read_at_exact(fd, cont_off, hdr, sizeof(hdr)) ||
        rd_be32(hdr) != 0x7f434e54u)
      return false;
  }
  const uint64_t cont_size = file_size - cont_off;
  {
    const char *cid_ptr = reinterpret_cast<const char *>(hdr + 0x40);
    size_t cid_len = 0;
    while (cid_len < 36 && cid_ptr[cid_len] != '\0')
      ++cid_len;
    out.header_cid.assign(cid_ptr, cid_len);
  }
  const uint32_t entry_count = rd_be32(hdr + 0x10);
  const uint32_t table_offset = rd_be32(hdr + 0x18);
  if (entry_count == 0 || entry_count > 4096)
    return false;
  const size_t table_bytes = static_cast<size_t>(entry_count) * 0x20u;
  if (static_cast<uint64_t>(table_offset) + table_bytes > cont_size)
    return false;
  std::vector<uint8_t> table(table_bytes);
  if (!read_at_exact(fd, cont_off + table_offset, table.data(), table_bytes))
    return false;
  for (uint32_t i = 0; i < entry_count; ++i) {
    const uint8_t *e = table.data() + static_cast<size_t>(i) * 0x20u;
    const uint32_t id = rd_be32(e);
    const uint32_t flags1 = rd_be32(e + 0x08);
    const uint32_t off = rd_be32(e + 0x10);
    const uint32_t sz = rd_be32(e + 0x14);
    if ((flags1 & 0x80000000u) != 0 || sz == 0 ||
        static_cast<uint64_t>(off) + sz > cont_size)
      continue;
    if (id == 0x1000u && sz <= 256u * 1024u && out.param_size == 0) {
      out.param_off = cont_off + off;
      out.param_size = sz;
      out.param_is_json = false;
    } else if (id == 0x2000u && sz <= 256u * 1024u) {
      out.param_off = cont_off + off;
      out.param_size = sz;
      out.param_is_json = true;
    } else if (id >= 0x1200u && id <= 0x121fu && sz <= 4u * 1024u * 1024u &&
               (id == 0x1200u || out.icon_size == 0)) {
      out.icon_off = cont_off + off;
      out.icon_size = sz;
    }
    if (const char *ename = pkg_entry_label(id)) {
      if (out.entries.size() < 64u)
        out.entries.push_back({id, ename, cont_off + off, sz});
    }
  }
  return true;
}

} // namespace

SfoMetadata parse_param_json_bytes(const uint8_t *data, size_t len) {
  SfoMetadata meta{};
  if (!data || len == 0)
    return meta;
  max_cjson::Root root(reinterpret_cast<const char *>(data), len);
  if (!root || !cJSON_IsObject(root.get()))
    return meta;
  auto get_str = [&](const char *k) -> std::string {
    cJSON *v = cJSON_GetObjectItemCaseSensitive(root.get(), k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
  };
  meta.title_id = get_str("titleId");
  meta.content_id = get_str("contentId");
  meta.version = get_str("contentVersion");
  if (meta.version.empty())
    meta.version = get_str("masterVersion");
  meta.category = get_str("applicationCategoryType");
  meta.sdk_version = format_ps_fw_str(get_str("sdkVersion"));
  meta.required_fw = format_ps_fw_str(get_str("requiredSystemSoftwareVersion"));
  cJSON *loc = cJSON_GetObjectItemCaseSensitive(root.get(), "localizedParameters");
  if (loc && cJSON_IsObject(loc)) {
    cJSON *en = cJSON_GetObjectItemCaseSensitive(loc, "en-US");
    if (!en)
      en = loc->child;
    if (en && cJSON_IsObject(en)) {
      cJSON *tn = cJSON_GetObjectItemCaseSensitive(en, "titleName");
      if (tn && cJSON_IsString(tn) && tn->valuestring)
        meta.title = tn->valuestring;
    }
  }
  meta.valid = !meta.title_id.empty() || !meta.content_id.empty() || !meta.title.empty();
  return meta;
}

SfoMetadata read_pkg_metadata_any(const std::string &pkg_path) {
  const PkgContainerInfo info = inspect_pkg_container(pkg_path);
  if (!info.valid)
    return {};
  SfoMetadata out{};
  out.title = info.title;
  out.title_id = info.title_id;
  out.content_id = info.content_id;
  out.version = info.version;
  out.category = info.category;
  out.sdk_version = info.sdk_version;
  out.required_fw = info.required_fw;
  out.valid = !out.title.empty() || !out.title_id.empty() ||
              !out.content_id.empty();
  return out;
}

PkgContainerInfo inspect_pkg_container(const std::string &pkg_path) {
  PkgContainerInfo info{};
  const int fd = ::open(pkg_path.c_str(), O_RDONLY);
  if (fd < 0)
    return info;
  struct stat st {};
  PkgLocatedEntries loc{};
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    info.file_size = static_cast<uint64_t>(st.st_size);
    if (locate_pkg_entries(fd, info.file_size, loc)) {
      info.valid = true;
      info.content_id = loc.header_cid;
      if (info.content_id.size() >= 16)
        info.title_id = info.content_id.substr(7, 9);
      info.has_icon = loc.icon_size > 0;
      info.icon_off = loc.icon_off;
      info.icon_size = loc.icon_size;
      info.entries = std::move(loc.entries);
      if (loc.param_size > 0) {
        std::vector<uint8_t> buf(loc.param_size);
        if (read_at_exact(fd, loc.param_off, buf.data(), buf.size())) {
          const SfoMetadata meta =
              loc.param_is_json ? parse_param_json_bytes(buf.data(), buf.size())
                                : parse_sfo_bytes(buf.data(), buf.size());
          if (meta.valid) {
            info.title = meta.title;
            if (!meta.title_id.empty())
              info.title_id = meta.title_id;
            if (!meta.content_id.empty())
              info.content_id = meta.content_id;
            info.version = meta.version;
            info.category = meta.category;
            info.sdk_version = meta.sdk_version;
            info.required_fw = meta.required_fw;
          }
        }
      }
    }
  }
  ::close(fd);
  return info;
}

bool extract_pkg_icon_png(const std::string &pkg_path,
                          std::vector<uint8_t> &out_png) {
  out_png.clear();
  const int fd = ::open(pkg_path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  PkgLocatedEntries loc{};
  bool ok = false;
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
      locate_pkg_entries(fd, static_cast<uint64_t>(st.st_size), loc) &&
      loc.icon_size >= 8) {
    out_png.resize(loc.icon_size);
    static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G',
                                             0x0d, 0x0a, 0x1a, 0x0a};
    ok = read_at_exact(fd, loc.icon_off, out_png.data(), out_png.size()) &&
         std::memcmp(out_png.data(), kPngMagic, 8) == 0;
    if (!ok)
      out_png.clear();
  }
  ::close(fd);
  return ok;
}

namespace {

bool has_pkg_extension(const std::string &path) {
  if (path.size() < 4)
    return false;
  const char *ext = path.c_str() + path.size() - 4;
  return (ext[0] == '.' && (ext[1] == 'p' || ext[1] == 'P') &&
          (ext[2] == 'k' || ext[2] == 'K') && (ext[3] == 'g' || ext[3] == 'G'));
}

bool read_small_file(const std::string &path, size_t max_bytes,
                     std::vector<uint8_t> &out) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  bool ok = false;
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
      static_cast<size_t>(st.st_size) <= max_bytes) {
    out.resize(static_cast<size_t>(st.st_size));
    ok = read_at_exact(fd, 0, out.data(), out.size());
    if (!ok)
      out.clear();
  }
  ::close(fd);
  return ok;
}

EntryTitleInfo probe_entry_title_info(const std::string &abs_path, bool is_dir) {
  EntryTitleInfo info{};
  if (is_dir) {
    std::vector<uint8_t> buf;
    SfoMetadata meta{};
    if (read_small_file(abs_path + "/sce_sys/param.json", 256u * 1024u, buf)) {
      meta = parse_param_json_bytes(buf.data(), buf.size());
    } else if (read_small_file(abs_path + "/sce_sys/param.sfo", 256u * 1024u,
                               buf)) {
      meta = parse_sfo_bytes(buf.data(), buf.size());
    }
    if (meta.valid)
      info.title = meta.title;
    struct stat ist {};
    info.has_icon =
        (::stat((abs_path + "/sce_sys/icon0.png").c_str(), &ist) == 0 &&
         S_ISREG(ist.st_mode) && ist.st_size > 8) ||
        (::stat((abs_path + "/icon0.png").c_str(), &ist) == 0 &&
         S_ISREG(ist.st_mode) && ist.st_size > 8);
    return info;
  }
  if (!has_pkg_extension(abs_path))
    return info;
  const int fd = ::open(abs_path.c_str(), O_RDONLY);
  if (fd < 0)
    return info;
  struct stat st {};
  PkgLocatedEntries loc{};
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
      locate_pkg_entries(fd, static_cast<uint64_t>(st.st_size), loc)) {
    info.has_icon = (loc.icon_size >= 8);
    if (loc.param_size > 0) {
      std::vector<uint8_t> buf(loc.param_size);
      if (read_at_exact(fd, loc.param_off, buf.data(), buf.size())) {
        const SfoMetadata meta = loc.param_is_json
                                     ? parse_param_json_bytes(buf.data(), buf.size())
                                     : parse_sfo_bytes(buf.data(), buf.size());
        if (meta.valid)
          info.title = meta.title;
      }
    }
  }
  ::close(fd);
  return info;
}

} // namespace

EntryTitleInfo resolve_entry_title_info(const std::string &abs_path,
                                        bool is_dir) {
  if (abs_path.empty() || (!is_dir && !has_pkg_extension(abs_path)))
    return {};

  struct CachedEntry {
    int64_t mtime_sec = 0;
    uint64_t size = 0;
    EntryTitleInfo info;
  };
  static std::mutex cache_mu;
  static std::unordered_map<std::string, CachedEntry> cache;

  struct stat st {};
  if (::stat(abs_path.c_str(), &st) != 0)
    return {};
  const int64_t mtime_sec = static_cast<int64_t>(st.st_mtime);
  const uint64_t sz = is_dir ? 0 : static_cast<uint64_t>(st.st_size);

  {
    std::lock_guard<std::mutex> lk(cache_mu);
    auto it = cache.find(abs_path);
    if (it != cache.end() && it->second.mtime_sec == mtime_sec &&
        it->second.size == sz) {
      return it->second.info;
    }
  }

  EntryTitleInfo info = probe_entry_title_info(abs_path, is_dir);
  {
    std::lock_guard<std::mutex> lk(cache_mu);
    if (cache.size() >= 512)
      cache.clear();
    cache[abs_path] = CachedEntry{mtime_sec, sz, info};
  }
  return info;
}

} // namespace max::daemon
