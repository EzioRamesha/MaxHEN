/* Copyright (C) 2026 MaxHEN
 *
 * Universal PS5 Backport Engine implementation.
 */
#include "ps5_backport_engine.hpp"

#include "atomic_fs.hpp"
#include "max_cjson.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::backport {
namespace {

constexpr uint32_t kElfMagic = 0x464C457Fu;
constexpr uint32_t kPs4FselfMagic = 0x1D3D154Fu;
constexpr uint32_t kPs5FselfMagic = 0xEEF51454u;

constexpr uint32_t kPtSceProcParam = 0x61000001u;
constexpr uint32_t kPtSceModuleParam = 0x61000002u;

uint16_t rd_le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rd_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t rd_le64(const uint8_t *p) {
  return static_cast<uint64_t>(rd_le32(p)) |
         (static_cast<uint64_t>(rd_le32(p + 4)) << 32);
}

uint64_t rd_be64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i)
    v = (v << 8) | p[i];
  return v;
}

void wr_le32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFFu);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void wr_be64(uint8_t *p, uint64_t v) {
  for (int i = 7; i >= 0; --i) {
    p[i] = static_cast<uint8_t>(v & 0xFFu);
    v >>= 8;
  }
}

std::string to_lower_ascii(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c + 32);
  }
  return s;
}

bool ends_with_ci(const std::string &s, const char *sfx) {
  const size_t sl = std::strlen(sfx);
  if (s.size() < sl)
    return false;
  return to_lower_ascii(s.substr(s.size() - sl)) == sfx;
}

bool is_target_binary_name(const std::string &name) {
  const std::string low = to_lower_ascii(name);
  if (ends_with_ci(low, ".bak"))
    return false;
  return low == "eboot.bin" || ends_with_ci(low, ".prx") ||
         ends_with_ci(low, ".sprx") || ends_with_ci(low, ".elf") ||
         ends_with_ci(low, ".self");
}

bool read_file_all(const std::string &path, std::vector<uint8_t> &out) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < 0 ||
      st.st_size > 256LL * 1024 * 1024) {
    ::close(fd);
    return false;
  }
  out.resize(static_cast<size_t>(st.st_size));
  size_t off = 0;
  while (off < out.size()) {
    const ssize_t n = ::read(fd, out.data() + off, out.size() - off);
    if (n <= 0) {
      ::close(fd);
      return false;
    }
    off += static_cast<size_t>(n);
  }
  ::close(fd);
  return true;
}

struct FselfSegMap {
  uint32_t phdr_idx = 0;
  uint64_t file_off = 0;
  uint64_t file_sz = 0;
};

// Locate ELF header offset and segment map for either raw ELF64 or unencrypted
// PS4/PS5 FSELF. Returns false for encrypted retail SELFs or non-ELF data.
bool locate_elf_view(const uint8_t *buf, size_t len, size_t &elf_hdr_off,
                     std::vector<FselfSegMap> &fself_segs,
                     std::string &fmt_out) {
  fself_segs.clear();
  if (!buf || len < 64)
    return false;

  const uint32_t magic = rd_le32(buf);
  if (magic == kElfMagic && buf[4] == 2u) {
    elf_hdr_off = 0;
    fmt_out = "elf";
    return true;
  }

  if (magic != kPs5FselfMagic && magic != kPs4FselfMagic)
    return false;

  const uint16_t entry_count = rd_le16(buf + 24);
  const size_t entries_sz = 32u + static_cast<size_t>(entry_count) * 32u;
  if (entries_sz + 64u > len) {
    fmt_out = "encrypted_self";
    return false;
  }

  if (rd_le32(buf + entries_sz) != kElfMagic || buf[entries_sz + 4] != 2u) {
    fmt_out = "encrypted_self";
    return false;
  }

  bool has_encrypted_seg = false;
  for (uint16_t i = 0; i < entry_count; ++i) {
    const size_t eoff = 32u + static_cast<size_t>(i) * 32u;
    const uint64_t flags = rd_le64(buf + eoff);
    const uint64_t foff = rd_le64(buf + eoff + 8);
    const uint64_t fsz = rd_le64(buf + eoff + 16);
    // Bit 1 (0x2) = encrypted segment in SELF; digest segments have bit 16 (0x10000)
    if ((flags & 0x2ULL) != 0)
      has_encrypted_seg = true;
    // Data segment entries have bit 11 (0x800: has_blocks) or bit 10 (0x400)
    // and NOT bit 16 (0x10000 digest) / bit 17 (0x20000 extinfo)
    if ((flags & 0x800ULL) != 0 && (flags & 0x2ULL) == 0 && fsz > 0 &&
        foff < len && fsz <= len - foff) {
      const uint32_t ph_idx = static_cast<uint32_t>((flags >> 20) & 0xFFFu);
      fself_segs.push_back({ph_idx, foff, fsz});
    }
  }

  if (has_encrypted_seg || fself_segs.empty()) {
    fmt_out = "encrypted_self";
    return false;
  }

  elf_hdr_off = entries_sz;
  fmt_out = (magic == kPs5FselfMagic) ? "ps5_fself" : "ps4_fself";
  return true;
}

// Map an ELF file offset (from a program header) to an offset inside `buf`.
bool map_elf_file_offset(const uint8_t *buf, size_t len, size_t elf_hdr_off,
                         const std::vector<FselfSegMap> &fself_segs,
                         uint32_t target_ph_idx, uint64_t target_elf_off,
                         uint64_t need_bytes, size_t &mapped_buf_off) {
  if (elf_hdr_off == 0 && fself_segs.empty()) {
    if (target_elf_off <= len && need_bytes <= len - target_elf_off) {
      mapped_buf_off = static_cast<size_t>(target_elf_off);
      return true;
    }
    return false;
  }

  // 1. Direct segment match by phdr index (when PT_SCE_PROCPARAM has its own entry).
  for (const auto &s : fself_segs) {
    if (s.phdr_idx == target_ph_idx && s.file_sz >= need_bytes &&
        s.file_off <= len && s.file_sz <= len - s.file_off) {
      mapped_buf_off = static_cast<size_t>(s.file_off);
      return true;
    }
  }

  // 2. Fallback: param block sits inside a PT_LOAD segment in the ELF.
  const uint16_t phnum = rd_le16(buf + elf_hdr_off + 56);
  const uint16_t phentsize = rd_le16(buf + elf_hdr_off + 54);
  const uint64_t phoff = rd_le64(buf + elf_hdr_off + 32);
  if (phentsize != 56u ||
      elf_hdr_off + phoff + static_cast<size_t>(phnum) * 56u > len) {
    return false;
  }
  for (const auto &s : fself_segs) {
    if (s.phdr_idx >= phnum)
      continue;
    const size_t p = elf_hdr_off + static_cast<size_t>(phoff) +
                     static_cast<size_t>(s.phdr_idx) * 56u;
    const uint64_t seg_elf_off = rd_le64(buf + p + 8);
    const uint64_t seg_elf_sz = rd_le64(buf + p + 32);
    if (target_elf_off >= seg_elf_off &&
        target_elf_off + need_bytes <= seg_elf_off + seg_elf_sz) {
      const uint64_t rel = target_elf_off - seg_elf_off;
      if (rel + need_bytes <= s.file_sz &&
          s.file_off + rel + need_bytes <= len) {
        mapped_buf_off = static_cast<size_t>(s.file_off + rel);
        return true;
      }
    }
  }
  return false;
}

bool is_complete_sce_version(const uint8_t *p, size_t len) {
  if (len < 21)
    return false;
  size_t off = 0;
  int count = 0;
  while (off < len) {
    if (off + 4 > len)
      return false;
    if (p[off] != 1u || p[off + 1] != 0u)
      return false;
    const uint16_t payload_sz = rd_le16(p + off + 2);
    const size_t rec_sz = static_cast<size_t>(payload_sz) + 4u;
    if (payload_sz < 17u || off + rec_sz > len)
      return false;
    off += rec_sz;
    ++count;
  }
  return count > 0;
}

bool find_sceversion_trailer(const uint8_t *buf, size_t len, size_t &recs_off,
                             size_t &recs_len) {
  if (len < 0x20)
    return false;
  const uint32_t magic = rd_le32(buf);
  if (magic != kPs4FselfMagic && magic != kPs5FselfMagic)
    return false;
  const uint64_t boundary = rd_le64(buf + 0x10);
  if (boundary < 0x20 || boundary > len)
    return false;
  const size_t start =
      (boundary > 0x0Fu) ? static_cast<size_t>(boundary - 0x0Fu) : 0u;
  if (len - start > 1024u * 1024u)
    return false;
  const size_t local_b = static_cast<size_t>(boundary) - start;
  const size_t max_bt = std::min<size_t>(0x0Fu, local_b);
  for (size_t bt = 0; bt <= max_bt; ++bt) {
    const size_t off = start + local_b - bt;
    const size_t rlen = len - off;
    if (is_complete_sce_version(buf + off, rlen)) {
      recs_off = off;
      recs_len = rlen;
      return true;
    }
  }
  return false;
}

bool looks_like_sdk_ver(uint32_t v) {
  if (v == 0)
    return false;
  const uint32_t maj = (v >> 24) & 0xFFu;
  return maj >= 0x01u && maj <= 0x25u;
}

bool inspect_or_patch_impl(uint8_t *buf, size_t len,
                           const BackportTarget *target,
                           bool &modified_out,
                           BinaryBackportInfo &info) {
  modified_out = false;
  info = {};
  size_t elf_hdr_off = 0;
  std::vector<FselfSegMap> fself_segs;
  if (!locate_elf_view(buf, len, elf_hdr_off, fself_segs, info.format))
    return false;

  const uint64_t e_phoff = rd_le64(buf + elf_hdr_off + 32);
  const uint16_t e_phentsize = rd_le16(buf + elf_hdr_off + 54);
  const uint16_t e_phnum = rd_le16(buf + elf_hdr_off + 56);
  if (e_phentsize != 56u ||
      elf_hdr_off + e_phoff + static_cast<size_t>(e_phnum) * 56u > len) {
    return false;
  }

  for (uint16_t i = 0; i < e_phnum; ++i) {
    const size_t p = elf_hdr_off + static_cast<size_t>(e_phoff) +
                     static_cast<size_t>(i) * 56u;
    const uint32_t p_type = rd_le32(buf + p);
    if (p_type != kPtSceProcParam && p_type != kPtSceModuleParam)
      continue;

    const uint64_t p_offset = rd_le64(buf + p + 8);
    const uint64_t p_filesz = rd_le64(buf + p + 32);
    if (p_filesz < 0x18u)
      continue;

    size_t mapped = 0;
    if (!map_elf_file_offset(buf, len, elf_hdr_off, fself_segs, i, p_offset,
                             0x18u, mapped)) {
      continue;
    }

    if (p_type == kPtSceProcParam) {
      const uint32_t mg = rd_le32(buf + mapped + 0x08);
      if (mg != 0 && mg != 0x4942524Fu) // 'ORBI'
        continue;
      info.has_proc_param = true;
    } else {
      const uint32_t mg = rd_le32(buf + mapped + 0x08);
      if (mg != 0 && mg != 0x3C13F4BFu)
        continue;
      info.has_module_param = true;
    }

    const uint32_t ps4_sdk = rd_le32(buf + mapped + 0x10);
    const uint32_t ps5_sdk = rd_le32(buf + mapped + 0x14);
    if (ps4_sdk > info.ps4_sdk)
      info.ps4_sdk = ps4_sdk;
    if (ps5_sdk > info.ps5_sdk)
      info.ps5_sdk = ps5_sdk;

    if (target) {
      if (target->ps4_sdk > 0 && looks_like_sdk_ver(ps4_sdk) &&
          ps4_sdk > target->ps4_sdk) {
        wr_le32(buf + mapped + 0x10, target->ps4_sdk);
        info.ps4_sdk = target->ps4_sdk;
        modified_out = true;
      }
      if (target->ps5_sdk > 0 && looks_like_sdk_ver(ps5_sdk) &&
          ps5_sdk > target->ps5_sdk) {
        wr_le32(buf + mapped + 0x14, target->ps5_sdk);
        info.ps5_sdk = target->ps5_sdk;
        modified_out = true;
      }
    }
  }

  // Also check / downgrade .sceversion trailer records if present.
  size_t r_off = 0;
  size_t r_len = 0;
  if (find_sceversion_trailer(buf, len, r_off, r_len)) {
    info.has_sceversion = true;
    size_t off = 0;
    const uint64_t target_be =
        target ? (static_cast<uint64_t>(target->fw_packed) << 32) : 0ULL;
    while (off < r_len) {
      const uint16_t payload_sz = rd_le16(buf + r_off + off + 2);
      const size_t voff = r_off + off + 5 + static_cast<size_t>(payload_sz) - 17u;
      if (voff + 8 <= r_off + r_len) {
        const uint64_t sv = rd_be64(buf + voff);
        if (sv > info.sceversion_sdk)
          info.sceversion_sdk = sv;
        if (target && target_be != 0 && (sv & 0xFFFF000000000000ULL) >
                                            (target_be & 0xFFFF000000000000ULL)) {
          wr_be64(buf + voff, target_be);
          modified_out = true;
        }
      }
      off += static_cast<size_t>(payload_sz) + 4u;
    }
  }

  // Raw NID remapping for lower-FW symbol compatibility (e.g. BackPork 6.xx libc.prx).
  if (target && target->fw_packed > 0) {
    struct NidRemapRule {
      uint32_t max_fw;
      const char *from;
      const char *to;
    };
    static constexpr NidRemapRule kNidRules[] = {
        {0x0761u, "4h6F1LLbTiw#A#B", "IWIBBdTHit4#A#B"},
    };
    const uint32_t target_fw_hi = (target->fw_packed >> 16) & 0xFFFFu;
    for (const auto &rule : kNidRules) {
      if (target_fw_hi > rule.max_fw)
        continue;
      const size_t nlen = std::strlen(rule.from);
      if (nlen == 0 || nlen != std::strlen(rule.to) || len < nlen)
        continue;
      for (size_t pos = 0; pos + nlen <= len;) {
        if (std::memcmp(buf + pos, rule.from, nlen) == 0) {
          std::memcpy(buf + pos, rule.to, nlen);
          modified_out = true;
          pos += nlen;
        } else {
          ++pos;
        }
      }
    }
  }

  return info.has_proc_param || info.has_module_param || info.has_sceversion;
}

void collect_dir_binaries(const std::string &dir, int depth,
                          std::vector<std::string> &out) {
  if (depth > 4)
    return;
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return;
  while (struct dirent *ent = ::readdir(d)) {
    if (ent->d_name[0] == '.')
      continue;
    const std::string full = dir + "/" + ent->d_name;
    struct stat st {};
    if (::stat(full.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      if (std::strcmp(ent->d_name, "sce_sys") == 0)
        continue;
      collect_dir_binaries(full, depth + 1, out);
    } else if (S_ISREG(st.st_mode) && is_target_binary_name(ent->d_name)) {
      out.push_back(full);
    }
  }
  ::closedir(d);
}

bool dir_exists(const std::string &p) {
  struct stat st {};
  return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool make_backup_once(const std::string &path, const std::vector<uint8_t> &orig) {
  const std::string bak = path + ".bak";
  struct stat st {};
  if (::stat(bak.c_str(), &st) == 0)
    return true; // Preserve original pre-backport backup
  return atomic_write_file(bak, orig.data(), orig.size());
}

} // namespace

std::string format_sdk_hex(uint32_t v) {
  char buf[16]{};
  std::snprintf(buf, sizeof(buf), "0x%08X", v);
  return buf;
}

bool resolve_backport_target(const std::string &spec, uint32_t host_fw_ver,
                             BackportTarget &out) {
  std::string s = to_lower_ascii(spec);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
    s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
    s.pop_back();
  if (s.empty())
    return false;

  if (s == "auto") {
    if (host_fw_ver == 0)
      return false;
    char tmp[16]{};
    std::snprintf(tmp, sizeof(tmp), "%02x.%02x",
                  (host_fw_ver >> 8) & 0xFFu, host_fw_ver & 0xFFu);
    s = tmp;
  }

  struct Preset {
    const char *key;
    const char *label;
    uint32_t ps5_sdk;
    uint32_t ps4_sdk;
    uint32_t fw_packed;
  };
  static constexpr Preset kPresets[] = {
      {"4.03", "04.03", 0x04000031u, 0x09040001u, 0x04000000u},
      {"04.03", "04.03", 0x04000031u, 0x09040001u, 0x04000000u},
      {"4.50", "04.50", 0x04500001u, 0x09040001u, 0x04500000u},
      {"04.50", "04.50", 0x04500001u, 0x09040001u, 0x04500000u},
      {"5.50", "05.50", 0x05500001u, 0x09500001u, 0x05500000u},
      {"05.50", "05.50", 0x05500001u, 0x09500001u, 0x05500000u},
      {"6.50", "06.50", 0x06500001u, 0x10000001u, 0x06500000u},
      {"06.50", "06.50", 0x06500001u, 0x10000001u, 0x06500000u},
      {"7.61", "07.61", 0x07610001u, 0x11000001u, 0x07610000u},
      {"07.61", "07.61", 0x07610001u, 0x11000001u, 0x07610000u},
      {"8.60", "08.60", 0x08600001u, 0x11500001u, 0x08600000u},
      {"08.60", "08.60", 0x08600001u, 0x11500001u, 0x08600000u},
      {"9.60", "09.60", 0x09600001u, 0x12000001u, 0x09600000u},
      {"09.60", "09.60", 0x09600001u, 0x12000001u, 0x09600000u},
      {"10.01", "10.01", 0x10010001u, 0x12500001u, 0x10010000u},
      {"11.40", "11.40", 0x11400005u, 0x12600001u, 0x11400000u},
      {"12.00", "12.00", 0x12000001u, 0x12700001u, 0x12000000u},
  };

  for (const auto &pr : kPresets) {
    if (s == pr.key) {
      out.label = pr.label;
      out.ps5_sdk = pr.ps5_sdk;
      out.ps4_sdk = pr.ps4_sdk;
      out.fw_packed = pr.fw_packed;
      out.param_fw_hex = format_sdk_hex(pr.fw_packed);
      out.param_sdk_hex = format_sdk_hex(pr.ps5_sdk);
      return true;
    }
  }

  // Custom "MM.mm" or "0xMMmmbbbb"
  if (s.rfind("0x", 0) == 0 && s.size() >= 6) {
    const uint32_t v = static_cast<uint32_t>(std::strtoul(s.c_str(), nullptr, 16));
    if (v == 0)
      return false;
    out.label = format_sdk_hex(v);
    out.ps5_sdk = v;
    out.ps4_sdk = 0x11000001u;
    out.fw_packed = v & 0xFFFF0000u;
    out.param_fw_hex = format_sdk_hex(out.fw_packed);
    out.param_sdk_hex = format_sdk_hex(out.ps5_sdk);
    return true;
  }

  const size_t dot = s.find('.');
  if (dot != std::string::npos) {
    const unsigned maj =
        static_cast<unsigned>(std::strtoul(s.substr(0, dot).c_str(), nullptr, 10));
    const unsigned min =
        static_cast<unsigned>(std::strtoul(s.substr(dot + 1).c_str(), nullptr, 10));
    if (maj >= 1 && maj <= 25 && min <= 99) {
      const uint32_t bcd = ((maj / 10u) << 28) | ((maj % 10u) << 24) |
                           ((min / 10u) << 20) | ((min % 10u) << 16);
      char lbl[16]{};
      std::snprintf(lbl, sizeof(lbl), "%02u.%02u", maj, min);
      out.label = lbl;
      out.fw_packed = bcd;
      out.ps5_sdk = bcd | 0x0001u;
      out.ps4_sdk = (maj <= 4) ? 0x09040001u : (maj <= 7 ? 0x11000001u : 0x12000001u);
      out.param_fw_hex = format_sdk_hex(out.fw_packed);
      out.param_sdk_hex = format_sdk_hex(out.ps5_sdk);
      return true;
    }
  }
  return false;
}

bool inspect_ps5_binary(const uint8_t *data, size_t len,
                        BinaryBackportInfo &out) {
  if (!data || len < 64)
    return false;
  bool dummy = false;
  // Const-safe because target == nullptr never mutates buffer.
  return inspect_or_patch_impl(const_cast<uint8_t *>(data), len, nullptr, dummy,
                               out);
}

bool patch_ps5_binary_sdk(std::vector<uint8_t> &buf,
                          const BackportTarget &target,
                          bool &modified_out,
                          BinaryBackportInfo *info_out) {
  BinaryBackportInfo info{};
  const bool ok = inspect_or_patch_impl(buf.data(), buf.size(), &target,
                                        modified_out, info);
  if (info_out)
    *info_out = info;
  return ok;
}

bool patch_param_json_bytes(std::vector<uint8_t> &json_bytes,
                            const BackportTarget &target,
                            bool &modified_out) {
  modified_out = false;
  if (json_bytes.empty())
    return false;
  std::string raw(reinterpret_cast<const char *>(json_bytes.data()),
                  json_bytes.size());
  cJSON *root = cJSON_Parse(raw.c_str());
  if (!root || !cJSON_IsObject(root)) {
    if (root)
      cJSON_Delete(root);
    return false;
  }

  auto lower_field = [&](const char *key, uint32_t tgt_val,
                         const std::string &tgt_hex) {
    cJSON *it = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!it || !cJSON_IsString(it) || !it->valuestring)
      return;
    const uint64_t cur = std::strtoull(it->valuestring, nullptr, 0);
    // param.json sometimes uses 16-hex-digit 0x0400003100000000 format
    const bool wide = (std::strlen(it->valuestring) > 12);
    const uint64_t cur32 = wide ? (cur >> 32) : cur;
    if (cur32 > tgt_val) {
      std::string rep = tgt_hex;
      if (wide) {
        char wbuf[24]{};
        std::snprintf(wbuf, sizeof(wbuf), "0x%08X00000000", tgt_val);
        rep = wbuf;
      }
      cJSON_DeleteItemFromObjectCaseSensitive(root, key);
      cJSON_AddStringToObject(root, key, rep.c_str());
      modified_out = true;
    }
  };

  lower_field("requiredSystemSoftwareVersion", target.fw_packed,
              target.param_fw_hex);
  lower_field("sdkVersion", target.ps5_sdk, target.param_sdk_hex);

  if (modified_out) {
    char *printed = cJSON_PrintUnformatted(root);
    if (printed) {
      const size_t plen = std::strlen(printed);
      json_bytes.assign(reinterpret_cast<const uint8_t *>(printed),
                        reinterpret_cast<const uint8_t *>(printed) + plen);
      std::free(printed);
    }
  }
  cJSON_Delete(root);
  return true;
}

BackportInspectResult inspect_game_backport(const std::string &game_dir) {
  BackportInspectResult res{};
  res.path = game_dir;
  if (!dir_exists(game_dir)) {
    res.error = "Game folder not found";
    return res;
  }

  res.has_fakelib =
      dir_exists(game_dir + "/fakelib") || dir_exists(game_dir + "/fakelib2");

  std::vector<uint8_t> pj;
  if (read_file_all(game_dir + "/sce_sys/param.json", pj)) {
    std::string raw(reinterpret_cast<const char *>(pj.data()), pj.size());
    if (cJSON *root = cJSON_Parse(raw.c_str())) {
      if (cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "titleId");
          it && cJSON_IsString(it) && it->valuestring)
        res.title_id = it->valuestring;
      if (cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "contentId");
          it && cJSON_IsString(it) && it->valuestring)
        res.content_id = it->valuestring;
      if (cJSON *it = cJSON_GetObjectItemCaseSensitive(
              root, "requiredSystemSoftwareVersion");
          it && cJSON_IsString(it) && it->valuestring)
        res.param_req_fw = it->valuestring;
      if (cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "sdkVersion");
          it && cJSON_IsString(it) && it->valuestring)
        res.param_sdk_ver = it->valuestring;
      cJSON_Delete(root);
    }
  }

  std::vector<std::string> files;
  collect_dir_binaries(game_dir, 0, files);
  res.total_binaries = static_cast<uint32_t>(files.size());

  for (const auto &f : files) {
    std::vector<uint8_t> buf;
    if (!read_file_all(f, buf))
      continue;
    BinaryBackportInfo bi{};
    const bool ok = inspect_ps5_binary(buf.data(), buf.size(), bi);
    if (to_lower_ascii(f).ends_with("/eboot.bin"))
      res.eboot_format = bi.format.empty() ? "unknown" : bi.format;
    if (bi.format == "encrypted_self") {
      ++res.encrypted_binaries;
      continue;
    }
    if (ok) {
      ++res.patchable_binaries;
      if (bi.ps5_sdk > res.max_ps5_sdk)
        res.max_ps5_sdk = bi.ps5_sdk;
      if (bi.ps4_sdk > res.max_ps4_sdk)
        res.max_ps4_sdk = bi.ps4_sdk;
    }
  }

  res.ok = true;
  return res;
}

BackportRunResult backport_game_folder(const BackportRunOptions &opts) {
  BackportRunResult res{};
  if (!dir_exists(opts.game_dir)) {
    res.error = "Game folder not found";
    return res;
  }

  BackportTarget target{};
  if (!resolve_backport_target(opts.target_fw, opts.host_fw_ver, target)) {
    res.error = "Invalid target firmware: " + opts.target_fw;
    return res;
  }
  res.target_label = target.label;
  res.target_ps5_sdk = target.ps5_sdk;

  if (opts.patch_param_json) {
    const std::string pjson_path = opts.game_dir + "/sce_sys/param.json";
    std::vector<uint8_t> pj;
    if (read_file_all(pjson_path, pj)) {
      const std::vector<uint8_t> orig = pj;
      bool mod = false;
      if (patch_param_json_bytes(pj, target, mod) && mod) {
        if (opts.create_backups)
          (void)make_backup_once(pjson_path, orig);
        if (atomic_write_file(pjson_path, pj.data(), pj.size())) {
          res.param_json_patched = true;
          res.patched_files.push_back("sce_sys/param.json");
        }
      }
    }
  }

  std::vector<std::string> files;
  collect_dir_binaries(opts.game_dir, 0, files);
  res.binaries_scanned = static_cast<uint32_t>(files.size());

  for (const auto &f : files) {
    std::vector<uint8_t> buf;
    if (!read_file_all(f, buf)) {
      ++res.binaries_skipped;
      continue;
    }
    const std::vector<uint8_t> orig = buf;
    bool mod = false;
    BinaryBackportInfo bi{};
    const bool ok = patch_ps5_binary_sdk(buf, target, mod, &bi);
    if (bi.format == "encrypted_self") {
      ++res.binaries_encrypted;
      continue;
    }
    if (!ok || !mod) {
      ++res.binaries_skipped;
      continue;
    }
    if (opts.create_backups)
      (void)make_backup_once(f, orig);
    if (!atomic_write_file(f, buf.data(), buf.size())) {
      res.error = "Failed writing patched binary: " + f;
      return res;
    }
    ++res.binaries_patched;
    if (f.size() > opts.game_dir.size() + 1)
      res.patched_files.push_back(f.substr(opts.game_dir.size() + 1));
    else
      res.patched_files.push_back(f);
  }

  res.ok = true;
  return res;
}

static void collect_bak_files(const std::string &dir, int depth,
                              std::vector<std::string> &out) {
  if (depth > 4)
    return;
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return;
  while (struct dirent *ent = ::readdir(d)) {
    if (ent->d_name[0] == '.')
      continue;
    const std::string full = dir + "/" + ent->d_name;
    struct stat st {};
    if (::stat(full.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode))
      collect_bak_files(full, depth + 1, out);
    else if (S_ISREG(st.st_mode) && ends_with_ci(ent->d_name, ".bak"))
      out.push_back(full);
  }
  ::closedir(d);
}

bool restore_game_backport(const std::string &game_dir, uint32_t &restored_out,
                           std::string &err_out) {
  restored_out = 0;
  if (!dir_exists(game_dir)) {
    err_out = "Game folder not found";
    return false;
  }
  std::vector<std::string> baks;
  collect_bak_files(game_dir, 0, baks);
  for (const auto &bak : baks) {
    if (bak.size() <= 4)
      continue;
    const std::string orig = bak.substr(0, bak.size() - 4);
    std::vector<uint8_t> data;
    if (!read_file_all(bak, data) ||
        !atomic_write_file(orig, data.data(), data.size())) {
      err_out = "Failed restoring " + orig;
      return false;
    }
    (void)::unlink(bak.c_str());
    ++restored_out;
  }
  return true;
}

static uint32_t bps_crc32(const uint8_t *d, size_t len) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < len; ++i) {
    c ^= d[i];
    for (int b = 0; b < 8; ++b)
      c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
  }
  return ~c;
}

bool apply_bps_patch(const std::vector<uint8_t> &src,
                     const std::vector<uint8_t> &patch,
                     std::vector<uint8_t> &dst_out,
                     std::string &err_out) {
  if (patch.size() < 16 || std::memcmp(patch.data(), "BPS1", 4) != 0) {
    err_out = "Invalid BPS1 header";
    return false;
  }
  const size_t footer_off = patch.size() - 12;
  const uint32_t want_patch_crc = rd_le32(patch.data() + footer_off + 8);
  if (bps_crc32(patch.data(), patch.size() - 4) != want_patch_crc) {
    err_out = "BPS patch CRC32 mismatch";
    return false;
  }
  const uint32_t want_src_crc = rd_le32(patch.data() + footer_off);
  const uint32_t want_dst_crc = rd_le32(patch.data() + footer_off + 4);
  if (bps_crc32(src.data(), src.size()) != want_src_crc) {
    err_out = "Source file CRC32 does not match BPS patch";
    return false;
  }

  size_t off = 4;
  auto read_vlq = [&](uint64_t &v) -> bool {
    v = 0;
    uint64_t shift = 1;
    while (off < footer_off) {
      const uint8_t x = patch[off++];
      v += static_cast<uint64_t>(x & 0x7Fu) * shift;
      if (x & 0x80u)
        return true;
      shift <<= 7;
      v += shift;
    }
    return false;
  };

  uint64_t src_sz = 0, dst_sz = 0, meta_sz = 0;
  if (!read_vlq(src_sz) || !read_vlq(dst_sz) || !read_vlq(meta_sz) ||
      src_sz != src.size() || dst_sz > 256ULL * 1024 * 1024 ||
      off + meta_sz > footer_off) {
    err_out = "Invalid BPS size/metadata";
    return false;
  }
  off += static_cast<size_t>(meta_sz);

  dst_out.assign(static_cast<size_t>(dst_sz), 0);
  size_t out_off = 0;
  int64_t src_rel = 0, dst_rel = 0;
  while (off < footer_off) {
    uint64_t data = 0;
    if (!read_vlq(data)) {
      err_out = "Truncated BPS stream";
      return false;
    }
    const uint64_t mode = data & 3ULL;
    const size_t len = static_cast<size_t>((data >> 2) + 1ULL);
    if (out_off + len > dst_out.size()) {
      err_out = "BPS output overflow";
      return false;
    }
    if (mode == 0) { // SourceRead
      if (out_off + len > src.size()) {
        err_out = "BPS SourceRead out of range";
        return false;
      }
      std::memcpy(dst_out.data() + out_off, src.data() + out_off, len);
      out_off += len;
    } else if (mode == 1) { // TargetRead
      if (off + len > footer_off) {
        err_out = "BPS TargetRead out of range";
        return false;
      }
      std::memcpy(dst_out.data() + out_off, patch.data() + off, len);
      off += len;
      out_off += len;
    } else {
      uint64_t delta_raw = 0;
      if (!read_vlq(delta_raw)) {
        err_out = "Truncated BPS copy offset";
        return false;
      }
      const int64_t sdelta = ((delta_raw & 1ULL) ? -1LL : 1LL) *
                             static_cast<int64_t>(delta_raw >> 1);
      if (mode == 2) { // SourceCopy
        src_rel += sdelta;
        if (src_rel < 0 || static_cast<size_t>(src_rel) + len > src.size()) {
          err_out = "BPS SourceCopy out of range";
          return false;
        }
        std::memcpy(dst_out.data() + out_off, src.data() + src_rel, len);
        src_rel += static_cast<int64_t>(len);
        out_off += len;
      } else { // TargetCopy
        dst_rel += sdelta;
        if (dst_rel < 0 || static_cast<size_t>(dst_rel) >= out_off) {
          err_out = "BPS TargetCopy out of range";
          return false;
        }
        for (size_t i = 0; i < len; ++i) {
          dst_out[out_off++] = dst_out[static_cast<size_t>(dst_rel++)];
        }
      }
    }
  }

  if (bps_crc32(dst_out.data(), dst_out.size()) != want_dst_crc) {
    err_out = "BPS target CRC32 mismatch";
    return false;
  }
  return true;
}

} // namespace max::daemon::backport
