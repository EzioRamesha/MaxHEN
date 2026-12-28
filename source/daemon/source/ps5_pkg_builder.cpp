/* Copyright (C) 2026 MaxHEN
 *
 * Streaming PS5 Debug / FPKG (\x7FFIH) package builder (ported from
 * itsmemac/Packwright Packwright.Pkg, GPL-3.0).
 */
#include "ps5_pkg_builder.hpp"

#include "ps5_backport_engine.hpp"

#include "max_cjson.hpp"
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"
#include "pkg_meta_reader.hpp"
#include "ps5_dds_encoder.hpp"
#include "ps5_image_reader.hpp"
#include "ps5_pkg_crypto.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace max::daemon::ps5_pkg {
namespace {

constexpr uint32_t kBlockSize = 0x10000u;
constexpr uint32_t kSpanSize = 0x40000u;
constexpr uint64_t kFihSize = 0x10000ULL;
constexpr uint64_t kSignedFlag = 0x800000000000ULL;

void wr_le16(uint8_t *p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v & 0xffu);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}
void wr_le32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xffu);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}
void wr_le64(uint8_t *p, uint64_t v) {
  wr_le32(p, static_cast<uint32_t>(v & 0xffffffffu));
  wr_le32(p + 4, static_cast<uint32_t>(v >> 32));
}
void wr_be16(uint8_t *p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xffu);
  p[1] = static_cast<uint8_t>(v & 0xffu);
}
void wr_be32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xffu);
  p[3] = static_cast<uint8_t>(v & 0xffu);
}
void wr_be64(uint8_t *p, uint64_t v) {
  wr_be32(p, static_cast<uint32_t>(v >> 32));
  wr_be32(p + 4, static_cast<uint32_t>(v & 0xffffffffu));
}

uint64_t align_up(uint64_t v, uint64_t a) { return ((v + a - 1) / a) * a; }

uint32_t rd_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
uint16_t rd_le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
uint64_t rd_le64(const uint8_t *p) {
  return static_cast<uint64_t>(rd_le32(p)) |
         (static_cast<uint64_t>(rd_le32(p + 4)) << 32);
}
uint32_t rd_be32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
uint64_t rd_be64(const uint8_t *p) {
  return (static_cast<uint64_t>(rd_be32(p)) << 32) |
         static_cast<uint64_t>(rd_be32(p + 4));
}

// ---- FlatPathTable (three-lane sponge over upper-cased ASCII path) ----------
uint64_t rotl64(uint64_t x, int n) { return (x << n) | (x >> (64 - n)); }
uint64_t rotr64(uint64_t x, int n) { return (x >> n) | (x << (64 - n)); }

constexpr uint8_t kFltHeaderSeed[16] = {0x51, 0x4f, 0xa2, 0x26, 0xab, 0x8a,
                                        0xca, 0x92, 0x4d, 0xc4, 0x1b, 0xa4,
                                        0x61, 0xb7, 0xbb, 0x09};

uint64_t flat_path_hash(const std::string &raw_path) {
  std::string up;
  up.reserve(raw_path.size());
  size_t start = (!raw_path.empty() && raw_path[0] == '/') ? 1 : 0;
  for (size_t i = start; i < raw_path.size(); ++i)
    up.push_back(
        static_cast<char>(std::toupper(static_cast<unsigned char>(raw_path[i]))));

  constexpr uint64_t kSeed0 = 0x92ca8aab26a24f51ULL;
  constexpr uint64_t kSeed1 = 0x09bbb761a41bc44dULL;
  constexpr uint64_t kRc = 0x8000000080008081ULL;
  uint64_t s0 = kSeed0, s1 = rotl64(kSeed0, 11), s2 = rotl64(kSeed0, 23);
  uint64_t tail = 0;
  const size_t len = up.size();
  if (len != 0) {
    const size_t words = (len - 1) >> 3;
    uint64_t a0 = s0, a1 = s1, a2 = s2;
    size_t off = 0;
    for (size_t i = 0; i < words; ++i) {
      const uint64_t w =
          rd_le64(reinterpret_cast<const uint8_t *>(up.data() + off));
      off += 8;
      a0 ^= w;
      const uint64_t t18 = rotr64(rotl64(a2 ^ a1, 5) ^ a0, 11);
      const uint64_t t12 = rotl64(rotl64(a2 ^ a0, 17) ^ a1, 11);
      a2 = rotr64(rotl64(a1 ^ a0, 1) ^ a2, 5);
      a0 = (~t12 & a2) ^ t18 ^ kRc;
      a1 = (~a2 & t18) ^ t12;
      a2 = (~t18 & t12) ^ a2;
    }
    s0 = a0;
    s1 = a1;
    s2 = a2;
    const size_t tail_len = ((len - 1) & 7u) + 1u;
    for (size_t j = 0; j < tail_len; ++j) {
      tail |= static_cast<uint64_t>(static_cast<uint8_t>(up[off + j]))
              << (8 * j);
    }
  }
  const uint64_t u16 = s1;
  uint64_t u11 = s2;
  const uint64_t u6 = tail ^ s0 ^ kSeed1;
  const uint64_t u17 = rotl64(u11 ^ u16, 5) ^ u6;
  const uint64_t u18 = rotl64(u11 ^ u6, 17) ^ u16;
  u11 = rotl64(u16 ^ u6, 1) ^ u11;
  return (~rotl64(u18, 11) & rotr64(u11, 5)) ^ rotr64(u17, 11) ^ kRc;
}

// ---- Entry Table IDs & Flags ------------------------------------------------
constexpr uint32_t kIdDigests = 0x0001u;
constexpr uint32_t kIdEntryKeys = 0x0010u;
constexpr uint32_t kIdImageKey = 0x0020u;
constexpr uint32_t kIdGeneralDigests = 0x0080u;
constexpr uint32_t kIdMetas = 0x0100u;
constexpr uint32_t kIdEntryNames = 0x0200u;
constexpr uint32_t kIdImageDigests = 0x040Au;
constexpr uint32_t kIdPlayGoChunk = 0x1001u;
constexpr uint32_t kIdParamJson = 0x2000u;
constexpr uint32_t kIdPlayGoHashTable = 0x2010u;
constexpr uint32_t kIdPlayGoFicm = 0x2011u;
constexpr uint32_t kFlags1Data = 0x08000000u;
constexpr uint32_t kFlags1Protected = 0x80000000u;

bool parse_two_digits(const char *p, uint32_t &out) {
  if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9')
    return false;
  out = static_cast<uint32_t>((p[0] - '0') * 10 + (p[1] - '0'));
  return true;
}

bool entry_id_of_sce_sys(const std::string &rel, uint32_t &out_id) {
  if (rel == "imagedigs.dat")
    return false;
  static const std::unordered_map<std::string, uint32_t> kMap = {
      {"license.dat", 0x0400},
      {"license.info", 0x0401},
      {"nptitle.dat", 0x0402},
      {"npbind.dat", 0x0403},
      {"selfinfo.dat", 0x0404},
      {"imageinfo.dat", 0x0406},
      {"target-deltainfo.dat", 0x0407},
      {"origin-deltainfo.dat", 0x0408},
      {"psreserved.dat", 0x0409},
      {"param.sfo", 0x1000},
      {"playgo-chunk.dat", 0x1001},
      {"playgo-chunk.sha", 0x1002},
      {"playgo-manifest.xml", 0x1003},
      {"pronunciation.xml", 0x1004},
      {"pronunciation.sig", 0x1005},
      {"pic1.png", 0x1006},
      {"pubtoolinfo.dat", 0x1007},
      {"app/playgo-chunk.dat", 0x1008},
      {"app/playgo-chunk.sha", 0x1009},
      {"app/playgo-manifest.xml", 0x100A},
      {"shareparam.json", 0x100B},
      {"shareoverlayimage.png", 0x100C},
      {"save_data.png", 0x100D},
      {"shareprivacyguardimage.png", 0x100E},
      {"icon0.png", 0x1200},
      {"pic0.png", 0x1220},
      {"snd0.at9", 0x1240},
      {"changeinfo/changeinfo.xml", 0x1260},
      {"icon0.dds", 0x1280},
      {"pic0.dds", 0x12A0},
      {"pic1.dds", 0x12C0},
      {"trophy2/trophy00.ucp", 0x1480},
      {"uds/uds00.ucp", 0x14A0},
      {"param.json", 0x2000},
      {"playgo-hash-table.dat", 0x2010},
      {"playgo-ficm.dat", 0x2011},
      {"uds/npbind.dat", 0x2020},
      {"trophy2/npbind.dat", 0x2021},
      {"pic2.png", 0x2040},
      {"pic2.dds", 0x2060},
      {"playgo-scenario.json", 0x3000},
  };
  auto it = kMap.find(rel);
  if (it != kMap.end()) {
    out_id = it->second;
    return true;
  }
  uint32_t n = 0;
  if (rel.size() == 12 && rel.rfind("icon0_", 0) == 0 &&
      parse_two_digits(rel.c_str() + 6, n) && n <= 30) {
    if (rel.compare(8, 4, ".png") == 0) {
      out_id = 0x1201u + n;
      return true;
    }
    if (rel.compare(8, 4, ".dds") == 0) {
      out_id = 0x1281u + n;
      return true;
    }
  }
  if (rel.size() == 11 && rel.rfind("pic1_", 0) == 0 &&
      parse_two_digits(rel.c_str() + 5, n) && n <= 30) {
    if (rel.compare(7, 4, ".png") == 0) {
      out_id = 0x1241u + n;
      return true;
    }
    if (rel.compare(7, 4, ".dds") == 0) {
      out_id = 0x12C1u + n;
      return true;
    }
  }
  if (rel.size() == 28 && rel.rfind("changeinfo/changeinfo_", 0) == 0 &&
      parse_two_digits(rel.c_str() + 22, n) &&
      rel.compare(24, 4, ".xml") == 0 && n <= 30) {
    out_id = 0x1261u + n;
    return true;
  }
  return false;
}

std::string entry_name_of(uint32_t id) {
  if (id >= 0x0400u && id <= 0x040Au)
    return {};
  static const std::unordered_map<uint32_t, const char *> kRev = {
      {0x1000, "param.sfo"},
      {0x1001, "playgo-chunk.dat"},
      {0x1002, "playgo-chunk.sha"},
      {0x1003, "playgo-manifest.xml"},
      {0x1004, "pronunciation.xml"},
      {0x1005, "pronunciation.sig"},
      {0x1006, "pic1.png"},
      {0x1007, "pubtoolinfo.dat"},
      {0x1008, "app/playgo-chunk.dat"},
      {0x1009, "app/playgo-chunk.sha"},
      {0x100A, "app/playgo-manifest.xml"},
      {0x100B, "shareparam.json"},
      {0x100C, "shareoverlayimage.png"},
      {0x100D, "save_data.png"},
      {0x100E, "shareprivacyguardimage.png"},
      {0x1200, "icon0.png"},
      {0x1220, "pic0.png"},
      {0x1240, "snd0.at9"},
      {0x1260, "changeinfo/changeinfo.xml"},
      {0x1280, "icon0.dds"},
      {0x12A0, "pic0.dds"},
      {0x12C0, "pic1.dds"},
      {0x1480, "trophy2/trophy00.ucp"},
      {0x14A0, "uds/uds00.ucp"},
      {0x2000, "param.json"},
      {0x2010, "playgo-hash-table.dat"},
      {0x2011, "playgo-ficm.dat"},
      {0x2020, "uds/npbind.dat"},
      {0x2021, "trophy2/npbind.dat"},
      {0x2040, "pic2.png"},
      {0x2060, "pic2.dds"},
      {0x3000, "playgo-scenario.json"},
  };
  auto it = kRev.find(id);
  if (it != kRev.end())
    return it->second;
  char buf[40]{};
  if (id >= 0x1201u && id <= 0x121Fu)
    std::snprintf(buf, sizeof(buf), "icon0_%02u.png", id - 0x1201u);
  else if (id >= 0x1241u && id <= 0x125Fu)
    std::snprintf(buf, sizeof(buf), "pic1_%02u.png", id - 0x1241u);
  else if (id >= 0x1261u && id <= 0x127Fu)
    std::snprintf(buf, sizeof(buf), "changeinfo/changeinfo_%02u.xml",
                  id - 0x1261u);
  else if (id >= 0x1281u && id <= 0x129Fu)
    std::snprintf(buf, sizeof(buf), "icon0_%02u.dds", id - 0x1281u);
  else if (id >= 0x12C1u && id <= 0x12DFu)
    std::snprintf(buf, sizeof(buf), "pic1_%02u.dds", id - 0x12C1u);
  return buf;
}

bool is_protected_entry(uint32_t id) {
  return (id >= 0x0400u && id <= 0x0409u && id != 0x0405u) ||
         id == 0x2020u || id == 0x2021u;
}
uint32_t entry_flags1(uint32_t id) {
  if (id == kIdDigests || id == kIdEntryNames)
    return 0x40000000u;
  if (id == kIdEntryKeys || id == kIdImageKey || id == kIdGeneralDigests ||
      id == kIdMetas)
    return 0x60000000u;
  if (id == kIdParamJson)
    return 0u;
  return is_protected_entry(id) ? kFlags1Protected : kFlags1Data;
}
uint32_t entry_flags2(uint32_t id) {
  if (!is_protected_entry(id))
    return 0u;
  return ((id == 0x0401u) ? 4u : 3u) << 12;
}
bool is_system_media(uint32_t id) {
  return id == 0x1006u || id == 0x100Du || id == 0x2040u || id == 0x2060u ||
         (id >= 0x1200u && id <= 0x125Fu) || (id >= 0x1280u && id <= 0x12DFu);
}

std::array<uint8_t, 32> compute_pkg_key(const std::string &cid,
                                        const std::string &passcode,
                                        uint32_t index) {
  uint8_t idx_be[4];
  wr_be32(idx_be, index);
  const auto h_idx = sha3_256(idx_be, 4);
  uint8_t cid_pad[48]{};
  std::memcpy(cid_pad, cid.data(), std::min<size_t>(cid.size(), 48));
  const auto h_cid = sha3_256(cid_pad, sizeof(cid_pad));
  uint8_t buf[96]{};
  std::memcpy(buf, h_idx.data(), 32);
  std::memcpy(buf + 32, h_cid.data(), 32);
  std::memcpy(buf + 64, passcode.data(), std::min<size_t>(passcode.size(), 32));
  return sha3_256(buf, sizeof(buf));
}

void fill_random_bytes(uint8_t *dst, size_t len, bool deterministic_zero) {
  if (deterministic_zero) {
    std::memset(dst, 0, len);
    return;
  }
  const int fd = ::open("/dev/urandom", O_RDONLY);
  if (fd >= 0) {
    size_t got = 0;
    while (got < len) {
      const ssize_t r = ::read(fd, dst + got, len - got);
      if (r <= 0)
        break;
      got += static_cast<size_t>(r);
    }
    ::close(fd);
    if (got == len)
      return;
  }
  uint32_t s = 0x13579BDFu;
  for (size_t i = 0; i < len; ++i) {
    s = s * 1664525u + 1013904223u;
    dst[i] = static_cast<uint8_t>(s >> 24);
  }
}

bool read_exact_fd(int fd, uint64_t off, uint8_t *dst, size_t len) {
  size_t done = 0;
  while (done < len) {
    const ssize_t r =
        ::pread(fd, dst + done, len - done, static_cast<off_t>(off + done));
    if (r <= 0) {
      if (r < 0 && errno == EINTR)
        continue;
      return false;
    }
    done += static_cast<size_t>(r);
  }
  return true;
}

bool write_exact_fd(int fd, uint64_t off, const uint8_t *src, size_t len) {
  size_t done = 0;
  while (done < len) {
    const ssize_t w =
        ::pwrite(fd, src + done, len - done, static_cast<off_t>(off + done));
    if (w <= 0) {
      if (w < 0 && errno == EINTR)
        continue;
      return false;
    }
    done += static_cast<size_t>(w);
  }
  return true;
}

bool read_file_all(const std::string &path, std::vector<uint8_t> &out) {
  out.clear();
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  bool ok = false;
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    out.resize(static_cast<size_t>(st.st_size));
    ok = out.empty() || read_exact_fd(fd, 0, out.data(), out.size());
  }
  ::close(fd);
  return ok;
}

bool is_raw_elf_bytes(const uint8_t *d, size_t len) {
  return len >= 64 && rd_le32(d) == 0x464C457Fu && d[4] == 2u;
}

uint64_t derive_fself_auth_id(const uint8_t *elf, size_t len, uint16_t e_type) {
  const bool is_exec_type = (e_type == 2u || e_type == 0xFE00u || e_type == 0xFE10u);
  const uint8_t tag = (16128u < len) ? elf[16128u] : 0u;
  if (tag == 64u)
    return is_exec_type ? 3530822107858473217ULL : 3530822107858473218ULL;
  if (tag == 128u)
    return is_exec_type ? 3530822107858472961ULL : 3530822107858472962ULL;
  return is_exec_type ? 3530822107858468865ULL : 3530822107858468866ULL;
}

bool make_ps5_fself(const std::vector<uint8_t> &elf,
                    std::vector<uint8_t> &out_self) {
  if (!is_raw_elf_bytes(elf.data(), elf.size()))
    return false;
  const uint16_t e_type = rd_le16(elf.data() + 16);
  const uint64_t e_phoff = rd_le64(elf.data() + 32);
  const uint16_t e_phentsize = rd_le16(elf.data() + 54);
  const uint16_t e_phnum = rd_le16(elf.data() + 56);
  if (e_phoff != 64u || e_phentsize != 56u ||
      64ULL + static_cast<uint64_t>(e_phnum) * 56ULL > elf.size()) {
    return false;
  }
  struct Seg {
    uint32_t phdr_idx;
    uint32_t file_off;
    uint32_t file_sz;
  };
  std::vector<Seg> segs;
  for (uint32_t i = 0; i < e_phnum; ++i) {
    const size_t p = 64u + i * 56u;
    const uint32_t p_type = rd_le32(elf.data() + p);
    const uint64_t p_off = rd_le64(elf.data() + p + 8);
    const uint64_t p_filesz = rd_le64(elf.data() + p + 32);
    if (p_filesz > 0 && p_off <= elf.size() && p_filesz <= elf.size() - p_off &&
        p_filesz <= 0x7FFFFFFFULL &&
        (p_type == 1u || p_type == 0x61000000u || p_type == 0x61000010u ||
         p_type == 0x6FFFFF00u)) {
      segs.push_back(
          {i, static_cast<uint32_t>(p_off), static_cast<uint32_t>(p_filesz)});
    }
  }
  if (segs.empty())
    return false;
  const uint32_t entry_count = static_cast<uint32_t>(segs.size() * 2u);
  const uint32_t entries_sz = 32u + entry_count * 32u;
  const uint32_t elf_hdr_sz = 64u + e_phnum * 56u;
  const uint32_t ex_info_off =
      static_cast<uint32_t>(align_up(entries_sz + elf_hdr_sz, 16));
  const uint32_t header_sz = ex_info_off + 64u + 48u;
  const uint32_t meta_sz = entry_count * 80u + 80u + 544u;
  if (header_sz > 65535u || meta_sz > 65535u)
    return false;

  std::vector<uint32_t> seg_offs(entry_count, 0);
  std::vector<uint32_t> dig_sizes(segs.size(), 0);
  uint32_t cur = header_sz + meta_sz;
  for (size_t i = 0; i < segs.size(); ++i) {
    dig_sizes[i] = ((segs[i].file_sz + 16384u - 1u) / 16384u) * 32u;
    seg_offs[i * 2] = cur;
    cur += dig_sizes[i];
    seg_offs[i * 2 + 1] = cur;
    cur += segs[i].file_sz;
    if (i + 1 < segs.size())
      cur = static_cast<uint32_t>(align_up(cur, 16));
  }

  out_self.assign(cur, 0);
  uint8_t *s = out_self.data();
  wr_le32(s, 0xEEF51454u);
  s[4] = 16;
  s[5] = 1;
  s[6] = 1;
  s[7] = 18;
  wr_le32(s + 8, 0x10000101u);
  wr_le16(s + 12, static_cast<uint16_t>(header_sz));
  wr_le16(s + 14, static_cast<uint16_t>(meta_sz));
  wr_le64(s + 16, cur);
  wr_le16(s + 24, static_cast<uint16_t>(entry_count));
  wr_le16(s + 26, 50u);

  for (size_t j = 0; j < segs.size(); ++j) {
    auto wr_ent = [&](size_t off, uint64_t flags, uint64_t foff, uint64_t sz) {
      wr_le64(s + off, flags);
      wr_le64(s + off + 8, foff);
      wr_le64(s + off + 16, sz);
      wr_le64(s + off + 24, sz);
    };
    const uint64_t f0 = (static_cast<uint64_t>(j * 2 + 1) << 20) | 0x10004ULL;
    const uint64_t f1 = (static_cast<uint64_t>(segs[j].phdr_idx) << 20) | 0x2804ULL;
    wr_ent(32u + j * 2u * 32u, f0, seg_offs[j * 2], dig_sizes[j]);
    wr_ent(32u + (j * 2u + 1u) * 32u, f1, seg_offs[j * 2 + 1], segs[j].file_sz);
  }

  std::memcpy(s + entries_sz, elf.data(), elf_hdr_sz);
  const uint64_t auth_id = derive_fself_auth_id(elf.data(), elf.size(), e_type);
  wr_le64(s + ex_info_off, auth_id);
  wr_le64(s + ex_info_off + 8, 1ULL);
  const auto elf_sha = sha256(elf.data(), elf.size());
  std::memcpy(s + ex_info_off + 32, elf_sha.data(), 32);
  wr_le64(s + ex_info_off + 64, 3ULL);
  wr_le32(s + header_sz + entry_count * 80u + 48u, 65536u);

  for (size_t k = 0; k < segs.size(); ++k) {
    std::memcpy(s + seg_offs[k * 2 + 1], elf.data() + segs[k].file_off,
                segs[k].file_sz);
  }
  return true;
}

std::vector<uint8_t> create_ps5_keystone(const std::string &passcode) {
  static constexpr uint8_t kHmacKey[32] = {
      0xFE, 0x2F, 0x86, 0xDC, 0x4C, 0x11, 0x0C, 0x93, 0xB1, 0xF6, 0x87,
      0xD2, 0xDA, 0x21, 0xB8, 0x78, 0x62, 0xFD, 0x16, 0xE3, 0x1D, 0xC0,
      0xF0, 0xA8, 0x32, 0x10, 0x35, 0xFD, 0xDF, 0x6C, 0x56, 0xB7,
  };
  static constexpr uint8_t kMacData[32] = {
      0x4B, 0xAC, 0x10, 0x05, 0x83, 0xDC, 0x7E, 0xD2, 0x17, 0x8D, 0x0C,
      0xE1, 0x99, 0xFE, 0xE9, 0xA2, 0xD7, 0x2C, 0x7B, 0x7B, 0x0A, 0x10,
      0xB7, 0x2F, 0xE4, 0xBE, 0x51, 0xD8, 0xBC, 0xA1, 0x88, 0x28,
  };
  std::vector<uint8_t> ks(96, 0);
  std::memcpy(ks.data(), "keystone", 8);
  wr_le16(ks.data() + 8, 3u);
  ks[10] = 0x01;
  const auto fp = hmac_sha256(kHmacKey, 32,
                              reinterpret_cast<const uint8_t *>(passcode.data()),
                              passcode.size());
  std::memcpy(ks.data() + 32, fp.data(), 32);
  const auto fin = hmac_sha256(kMacData, 32, ks.data(), 64);
  std::memcpy(ks.data() + 64, fin.data(), 32);
  return ks;
}

bool is_module_file(const std::string &abs_path, uint64_t size) {
  if (size < 4)
    return false;
  const int fd = ::open(abs_path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  uint8_t m[4]{};
  const bool ok = read_exact_fd(fd, 0, m, 4);
  ::close(fd);
  if (!ok)
    return false;
  const uint32_t v = rd_le32(m);
  return v == 0x1D3D154Fu || v == 0xEEF51454u || v == 0x464C457Fu;
}

struct SourceItem {
  std::string rel_path;
  std::string abs_path;
  uint64_t size = 0;
  bool is_module = false;
  std::vector<uint8_t> inline_data;
  std::function<bool(uint64_t off, uint8_t *dst, size_t len)> stream_read;
};

std::string fold_ascii_lower(const std::string &s) {
  std::string out = s;
  for (char &c : out) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<char>(c + 32);
  }
  return out;
}

bool is_fs_junk_name(const char *name) {
  if (!name || !*name)
    return true;
  if (name[0] == '.' && name[1] == '_')
    return true;
  const std::string low = fold_ascii_lower(name);
  if (low.size() > 4 && low.compare(low.size() - 4, 4, ".url") == 0)
    return true;
  if (low.size() > 4 &&
      (low.compare(low.size() - 4, 4, ".gp4") == 0 ||
       low.compare(low.size() - 4, 4, ".gp5") == 0))
    return true;
  if (low.size() > 6 && low.compare(low.size() - 6, 6, ".esbak") == 0)
    return true;
  static const std::unordered_set<std::string> kJunk = {
      ".ds_store", ".localized", ".lsoverride", ".apdisk", ".volumeicon.icns",
      "icon\r", "thumbs.db", "ehthumbs.db", "ehthumbs_vista.db", "desktop.ini",
      "__macosx", ".spotlight-v100", ".trashes", ".fseventsd",
      ".temporaryitems", ".documentrevisions-v100", ".appledouble",
      "$recycle.bin", "system volume information",
  };
  return kJunk.find(low) != kJunk.end();
}

bool validate_inner_name_rules(const std::vector<SourceItem> &files,
                               const std::vector<std::string> &dirs,
                               std::string &err) {
  std::map<std::string, std::unordered_map<std::string, std::string>> per_dir;
  auto check_entry = [&](const std::string &rel) -> bool {
    if (rel.empty())
      return true;
    const size_t sl = rel.find_last_of('/');
    const std::string parent = (sl == std::string::npos) ? "" : rel.substr(0, sl);
    const std::string name = (sl == std::string::npos) ? rel : rel.substr(sl + 1);
    if (name.size() > 255u) {
      err = "Filename exceeds 255 bytes: " + rel;
      return false;
    }
    const std::string folded = fold_ascii_lower(name);
    auto &seen = per_dir[parent];
    auto it = seen.find(folded);
    if (it != seen.end() && it->second != rel) {
      err = "Case-colliding names in folder: " + it->second + " and " + rel;
      return false;
    }
    seen[folded] = rel;
    return true;
  };
  for (const auto &d : dirs) {
    if (!check_entry(d))
      return false;
  }
  for (const auto &f : files) {
    if (!check_entry(f.rel_path))
      return false;
  }
  return true;
}

std::string normalize_pfs_content_version(const std::string &raw) {
  // Expected format: NN.NNN.NNN (10 ASCII bytes)
  if (raw.size() == 10 &&
      std::isdigit(static_cast<unsigned char>(raw[0])) &&
      std::isdigit(static_cast<unsigned char>(raw[1])) && raw[2] == '.' &&
      std::isdigit(static_cast<unsigned char>(raw[3])) &&
      std::isdigit(static_cast<unsigned char>(raw[4])) &&
      std::isdigit(static_cast<unsigned char>(raw[5])) && raw[6] == '.' &&
      std::isdigit(static_cast<unsigned char>(raw[7])) &&
      std::isdigit(static_cast<unsigned char>(raw[8])) &&
      std::isdigit(static_cast<unsigned char>(raw[9]))) {
    return raw;
  }
  return "01.000.000";
}

bool iequals_ascii(const std::string &a, const char *b) {
  const size_t blen = std::strlen(b);
  if (a.size() != blen)
    return false;
  for (size_t i = 0; i < blen; ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

bool starts_with_icase(const std::string &s, const char *prefix) {
  const size_t plen = std::strlen(prefix);
  if (s.size() < plen)
    return false;
  for (size_t i = 0; i < plen; ++i) {
    if (std::tolower(static_cast<unsigned char>(s[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i])))
      return false;
  }
  return true;
}

bool is_excluded_dump_leftover(const std::string &rel) {
  if (rel.empty())
    return false;
  const size_t slash = rel.find_last_of('/');
  const std::string base =
      (slash == std::string::npos) ? rel : rel.substr(slash + 1);
  if (base.size() >= 2 && base[0] == '.' && base[1] == '_')
    return true;
  if (iequals_ascii(rel, "entitlements.txt") ||
      iequals_ascii(rel, "entitlement_key.dat") ||
      iequals_ascii(rel, "decrypted") ||
      starts_with_icase(rel, "decrypted/") ||
      iequals_ascii(rel, "_DUBLEX_") ||
      starts_with_icase(rel, "_DUBLEX_/") ||
      iequals_ascii(rel, "Engine/Saved") ||
      starts_with_icase(rel, "Engine/Saved/") ||
      iequals_ascii(rel, "ampr_emu.index") ||
      iequals_ascii(rel, "fakelib/ampr_emu.index") ||
      iequals_ascii(rel, "fakelib/libSceAmpr.sprx") ||
      iequals_ascii(rel, "fakelib/libScePlayGo.sprx") ||
      iequals_ascii(rel, "fakelib2/libScePlayGo.sprx") ||
      iequals_ascii(rel, "dlc_emu.ini") ||
      iequals_ascii(rel, "fakelib/libSceAppContent.sprx") ||
      iequals_ascii(rel, "fakelib/libSceAppContent.prx") ||
      iequals_ascii(rel, "fakelib/libSceNpEntitlementAccess.sprx") ||
      iequals_ascii(rel, "fakelib/libSceNpEntitlementAccess.prx") ||
      iequals_ascii(rel, "fakelib/libSceGameUpdate.sprx") ||
      iequals_ascii(rel, "fakelib/libSceGameUpdate.prx") ||
      iequals_ascii(rel, "fakelib2/libSceAppContent.sprx") ||
      iequals_ascii(rel, "fakelib2/libSceAppContent.prx") ||
      iequals_ascii(rel, "fakelib2/libSceNpEntitlementAccess.sprx") ||
      iequals_ascii(rel, "fakelib2/libSceNpEntitlementAccess.prx") ||
      iequals_ascii(rel, "fakelib2/libSceGameUpdate.sprx") ||
      iequals_ascii(rel, "fakelib2/libSceGameUpdate.prx") ||
      iequals_ascii(rel, "ampr_commands.bin") ||
      iequals_ascii(rel, "ampr_emu.log") ||
      iequals_ascii(rel, "apr_emu.log") ||
      iequals_ascii(rel, "ampr_assets.index") ||
      iequals_ascii(rel, "ampr_assets.index.crc") ||
      iequals_ascii(rel, "ampr_assets.index.runtime") ||
      iequals_ascii(rel, "sce_suppl") ||
      starts_with_icase(rel, "sce_suppl/") ||
      iequals_ascii(rel, "sce_sc") ||
      starts_with_icase(rel, "sce_sc/") ||
      iequals_ascii(rel, "sce_sys/lem_notification.dat") ||
      iequals_ascii(rel, "playgo-languages") ||
      starts_with_icase(rel, "playgo-languages/") ||
      iequals_ascii(rel, "playgo-chunks") ||
      starts_with_icase(rel, "playgo-chunks/")) {
    return true;
  }
  // Strip */Saved/Config/*/*.ini left behind by Unreal Engine dumps.
  const size_t p1 = rel.find('/');
  if (p1 != std::string::npos) {
    const std::string sub = rel.substr(p1 + 1);
    if (starts_with_icase(sub, "Saved/Config/") && sub.size() > 4 &&
        iequals_ascii(sub.substr(sub.size() - 4), ".ini")) {
      return true;
    }
  }
  return false;
}

bool collect_tree(const std::string &root, const std::string &rel_prefix,
                  std::vector<std::string> &dirs,
                  std::vector<SourceItem> &files) {
  const std::string cur = rel_prefix.empty() ? root : (root + "/" + rel_prefix);
  DIR *d = ::opendir(cur.c_str());
  if (!d)
    return false;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    if (is_fs_junk_name(de->d_name))
      continue;
    const std::string rel =
        rel_prefix.empty() ? de->d_name : (rel_prefix + "/" + de->d_name);
    if (is_excluded_dump_leftover(rel))
      continue;
    const std::string abs = root + "/" + rel;
    struct stat st {};
    if (::lstat(abs.c_str(), &st) != 0 || S_ISLNK(st.st_mode))
      continue;
    if (S_ISDIR(st.st_mode)) {
      dirs.push_back(rel);
      if (!collect_tree(root, rel, dirs, files)) {
        ::closedir(d);
        return false;
      }
    } else if (S_ISREG(st.st_mode)) {
      const uint64_t sz = static_cast<uint64_t>(st.st_size);
      files.push_back({rel, abs, sz, is_module_file(abs, sz), {}, {}});
    }
  }
  ::closedir(d);
  return true;
}

// ---- Inner Image Planner ----------------------------------------------------
struct InnerFilePlan {
  std::string rel_path;
  std::string abs_path;
  uint64_t size = 0;
  uint32_t inode = 0;
  uint32_t afid = 0;
  uint64_t logical_offset = 0;
  bool is_exec = false;
  bool in_sce_sys = false;
  std::vector<uint8_t> inline_data;
  std::function<bool(uint64_t off, uint8_t *dst, size_t len)> stream_read;
};

struct InnerDir;
struct InnerFileNode {
  std::string name;
  std::string full_path;
  uint64_t size = 0;
  bool is_exec = false;
  InnerDir *parent = nullptr;
  uint32_t inode = 0;
  uint32_t afid = 0;
  uint64_t logical_offset = 0;
  int32_t dirent_offset = -1;
  bool in_sce_sys() const {
    return full_path.rfind("/sce_sys/", 0) == 0;
  }
};

struct InnerDirent {
  uint32_t inode = 0;
  int32_t type = 0; // 2=file, 3=dir, 4=dot, 5=dotdot
  std::string name;
  uint32_t ent_size = 0;
};

struct InnerDir {
  std::string name;
  std::string full_path;
  InnerDir *parent = nullptr;
  std::vector<InnerDir *> subdirs;
  std::vector<InnerFileNode *> files;
  uint32_t inode = 0;
  int32_t dirent_offset = -1;
  std::vector<InnerDirent> dirents;
};

uint32_t calc_dirent_size(size_t name_len) {
  uint32_t sz = static_cast<uint32_t>(name_len + 17);
  if (sz % 8 != 0)
    sz += 8 - (sz % 8);
  return sz;
}

void serialize_dirents(const std::vector<InnerDirent> &dirents,
                       std::vector<uint8_t> &out) {
  out.clear();
  for (const auto &d : dirents) {
    const size_t pos = out.size();
    out.resize(pos + d.ent_size, 0);
    wr_le32(out.data() + pos, d.inode);
    wr_le32(out.data() + pos + 4, static_cast<uint32_t>(d.type));
    wr_le32(out.data() + pos + 8, static_cast<uint32_t>(d.name.size()));
    wr_le32(out.data() + pos + 12, d.ent_size);
    if (!d.name.empty())
      std::memcpy(out.data() + pos + 16, d.name.data(), d.name.size());
  }
  const size_t padded =
      std::max<size_t>(1, (out.size() + kBlockSize - 1) / kBlockSize) *
      kBlockSize;
  out.resize(padded, 0);
}

void build_dirents_recursive(InnerDir *dir) {
  dir->dirents.clear();
  auto add = [&](uint32_t ino, int32_t type, const std::string &name) {
    InnerDirent e;
    e.inode = ino;
    e.type = type;
    e.name = name;
    e.ent_size = calc_dirent_size(name.size());
    dir->dirents.push_back(std::move(e));
  };
  add(dir->inode, 4, ".");
  add(dir->parent ? dir->parent->inode : dir->inode, 5, "..");
  std::sort(dir->subdirs.begin(), dir->subdirs.end(),
            [](const InnerDir *a, const InnerDir *b) {
              return a->name < b->name;
            });
  std::sort(dir->files.begin(), dir->files.end(),
            [](const InnerFileNode *a, const InnerFileNode *b) {
              return a->name < b->name;
            });
  for (const InnerDir *sd : dir->subdirs)
    add(sd->inode, 3, sd->name);
  for (const InnerFileNode *fn : dir->files)
    add(fn->inode, 2, fn->name);

  std::unordered_map<std::string, int32_t> offsets;
  int32_t offset = 0, prev_off = 0;
  InnerDirent *prev = nullptr;
  for (auto &e : dir->dirents) {
    const int32_t boundary =
        (offset / static_cast<int32_t>(kBlockSize) + 1) *
        static_cast<int32_t>(kBlockSize);
    if ((offset % static_cast<int32_t>(kBlockSize)) != 0 &&
        offset + static_cast<int32_t>(e.ent_size) >= boundary) {
      if (prev)
        prev->ent_size = static_cast<uint32_t>(boundary - prev_off);
      offset = boundary;
    }
    offsets[e.name] = offset;
    prev = &e;
    prev_off = offset;
    offset += static_cast<int32_t>(e.ent_size);
  }
  for (InnerDir *sd : dir->subdirs)
    sd->dirent_offset = offsets[sd->name];
  for (InnerFileNode *fn : dir->files)
    fn->dirent_offset = offsets[fn->name];
  for (InnerDir *sd : dir->subdirs)
    build_dirents_recursive(sd);
}

struct InnerPlanResult {
  std::vector<InnerFilePlan> files;
  uint64_t data_end = 0;
  uint64_t metadata_offset = 0;
  std::vector<uint8_t> metadata;
  uint64_t mount_size = 0;
  uint32_t content_inodes = 0;
  uint32_t app_file_count = 0;
};

bool plan_inner_image(const std::vector<SourceItem> &ordered_items,
                      const std::vector<std::string> &dirs,
                      InnerPlanResult &out, std::string &err) {
  (void)err;
  std::vector<std::unique_ptr<InnerDir>> dir_pool;
  std::vector<std::unique_ptr<InnerFileNode>> file_pool;
  std::unordered_map<std::string, InnerDir *> dir_map;

  auto mk_dir = [&](const std::string &name, const std::string &full,
                    InnerDir *parent) -> InnerDir * {
    auto d = std::make_unique<InnerDir>();
    d->name = name;
    d->full_path = full;
    d->parent = parent;
    InnerDir *raw = d.get();
    dir_pool.push_back(std::move(d));
    return raw;
  };
  InnerDir *uroot = mk_dir("", "", nullptr);
  dir_map[""] = uroot;

  std::function<InnerDir *(const std::string &)> get_dir =
      [&](const std::string &path) -> InnerDir * {
    auto it = dir_map.find(path);
    if (it != dir_map.end())
      return it->second;
    const size_t sl = path.find_last_of('/');
    InnerDir *parent =
        (sl == std::string::npos) ? uroot : get_dir(path.substr(0, sl));
    const std::string name =
        (sl == std::string::npos) ? path : path.substr(sl + 1);
    InnerDir *d = mk_dir(name, "/" + path, parent);
    parent->subdirs.push_back(d);
    dir_map[path] = d;
    return d;
  };

  for (const auto &d : dirs) {
    std::string trimmed = d;
    while (!trimmed.empty() && trimmed.front() == '/')
      trimmed.erase(0, 1);
    while (!trimmed.empty() && trimmed.back() == '/')
      trimmed.pop_back();
    if (!trimmed.empty())
      (void)get_dir(trimmed);
  }

  std::vector<InnerFileNode *> afid_order;
  for (const auto &it : ordered_items) {
    const size_t sl = it.rel_path.find_last_of('/');
    InnerDir *parent = (sl == std::string::npos)
                           ? uroot
                           : get_dir(it.rel_path.substr(0, sl));
    auto fn = std::make_unique<InnerFileNode>();
    fn->name = (sl == std::string::npos) ? it.rel_path
                                         : it.rel_path.substr(sl + 1);
    fn->full_path = "/" + it.rel_path;
    fn->size = it.size;
    fn->is_exec = it.is_module;
    fn->parent = parent;
    InnerFileNode *raw = fn.get();
    parent->files.push_back(raw);
    afid_order.push_back(raw);
    file_pool.push_back(std::move(fn));
  }

  std::vector<InnerDir *> dirs_pre, dirs_post;
  std::function<void(InnerDir *)> collect_pre = [&](InnerDir *d) {
    std::sort(d->subdirs.begin(), d->subdirs.end(),
              [](const InnerDir *a, const InnerDir *b) {
                return a->name < b->name;
              });
    dirs_pre.push_back(d);
    for (InnerDir *sd : d->subdirs)
      collect_pre(sd);
  };
  std::function<void(InnerDir *)> collect_post = [&](InnerDir *d) {
    for (InnerDir *sd : d->subdirs)
      collect_post(sd);
    dirs_post.push_back(d);
  };
  collect_pre(uroot);
  collect_post(uroot);

  uint32_t next_ino = 4;
  for (InnerDir *d : dirs_pre)
    d->inode = next_ino++;
  std::vector<InnerFileNode *> files_by_inode;
  for (InnerDir *d : dirs_post) {
    std::sort(d->files.begin(), d->files.end(),
              [](const InnerFileNode *a, const InnerFileNode *b) {
                return a->name < b->name;
              });
    for (InnerFileNode *fn : d->files) {
      fn->inode = next_ino++;
      files_by_inode.push_back(fn);
    }
  }
  const uint32_t inode_count = next_ino;
  uint64_t cursor = 0;
  uint64_t cur_ublk = 0;
  uint32_t cur_ublk_entries = 0;
  for (size_t i = 0; i < afid_order.size(); ++i) {
    const uint64_t fsz = afid_order[i]->size;
    if (fsz > 0) {
      const uint64_t ublk = cursor >> 18;
      if (ublk != cur_ublk) {
        cur_ublk = ublk;
        cur_ublk_entries = 0;
      }
      // Keep <= 28 file spans per 256 KiB ublock so NAPS RUN records never push
      // a ublock past the 32-entry PS5 limit.
      if (cur_ublk_entries >= 28u) {
        cursor = align_up(cursor, 0x40000ULL);
        cur_ublk = cursor >> 18;
        cur_ublk_entries = 0;
      }
    }
    afid_order[i]->afid = static_cast<uint32_t>(i);
    afid_order[i]->logical_offset = cursor;
    if (fsz > 0) {
      const uint64_t end_off = cursor + fsz;
      const uint64_t end_ublk = (end_off - 1u) >> 18;
      if (end_ublk == cur_ublk) {
        ++cur_ublk_entries;
      } else {
        cur_ublk = end_ublk;
        cur_ublk_entries = 1;
      }
      cursor = end_off;
    }
  }
  const uint64_t data_end = cursor;

  build_dirents_recursive(uroot);

  auto is_sce_sys_dir = [](const InnerDir *d) {
    return d->full_path == "/sce_sys" ||
           d->full_path.rfind("/sce_sys/", 0) == 0;
  };
  auto pack_inode = [](uint32_t ino, bool is_dir, bool apr, uint32_t afid) {
    uint64_t packed = ino & 0xFFFFFFULL;
    if (is_dir)
      packed |= 0x40000000ULL;
    if (!apr)
      packed |= 0x80000000ULL;
    return packed |
           ((is_dir ? 0xFFFFFFULL : static_cast<uint64_t>(afid)) << 40);
  };

  std::vector<std::pair<uint64_t, uint64_t>> inode_flt, apr_flt;
  for (const InnerDir *d : dirs_pre) {
    if (d != uroot) {
      inode_flt.emplace_back(
          flat_path_hash(d->full_path),
          pack_inode(d->inode, true, !is_sce_sys_dir(d), 0));
    }
  }
  for (const InnerFileNode *f : files_by_inode) {
    const bool apr = !f->in_sce_sys();
    inode_flt.emplace_back(flat_path_hash(f->full_path),
                           pack_inode(f->inode, false, apr, f->afid));
    if (apr) {
      apr_flt.emplace_back(
          flat_path_hash(f->full_path),
          (f->size & 0xFFFFFFFFFFULL) | (static_cast<uint64_t>(f->afid) << 40));
    }
  }
  auto write_flt = [](std::vector<std::pair<uint64_t, uint64_t>> &entries,
                      std::vector<uint8_t> &out_raw,
                      std::vector<uint8_t> &out_pad) {
    std::sort(entries.begin(), entries.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    out_raw.assign(0x40u + entries.size() * 16u, 0);
    wr_le32(out_raw.data(), 1);
    out_raw[0x04] = 0x10;
    wr_le32(out_raw.data() + 0x08, 0x40);
    out_raw[0x20] = 0x7F;
    out_raw[0x21] = 'F';
    out_raw[0x22] = 'L';
    out_raw[0x23] = 'T';
    wr_le32(out_raw.data() + 0x2C, static_cast<uint32_t>(entries.size()));
    std::memcpy(out_raw.data() + 0x30, kFltHeaderSeed, 16);
    for (size_t i = 0; i < entries.size(); ++i) {
      wr_le64(out_raw.data() + 0x40u + i * 16u, entries[i].first);
      wr_le64(out_raw.data() + 0x40u + i * 16u + 8u, entries[i].second);
    }
    const size_t padded =
        std::max<size_t>(1, (out_raw.size() + kBlockSize - 1) / kBlockSize) *
        kBlockSize;
    out_pad = out_raw;
    out_pad.resize(padded, 0);
  };

  std::vector<uint8_t> inode_flt_raw, inode_flt_pad, apr_flt_raw, apr_flt_pad;
  write_flt(inode_flt, inode_flt_raw, inode_flt_pad);
  write_flt(apr_flt, apr_flt_raw, apr_flt_pad);

  const size_t afid_count = afid_order.size() + 3;
  std::vector<uint8_t> afid_raw(afid_count * 4u, 0);
  wr_le32(afid_raw.data(), static_cast<uint32_t>(afid_order.size() + 2));
  for (size_t i = 0; i < afid_order.size(); ++i)
    wr_le32(afid_raw.data() + (i + 1) * 4u, afid_order[i]->inode);
  wr_le32(afid_raw.data() + (afid_order.size() + 1) * 4u, 0xFFFFFFFFu);
  wr_le32(afid_raw.data() + (afid_order.size() + 2) * 4u, 0xFFFFFFFFu);
  std::vector<uint8_t> afid_pad = afid_raw;
  afid_pad.resize(
      std::max<size_t>(1, (afid_raw.size() + kBlockSize - 1) / kBlockSize) *
          kBlockSize,
      0);

  std::vector<InnerDirent> sr_dirents = {
      {1, 2, "inode_flat_path_table", calc_dirent_size(21)},
      {2, 2, "apr_flat_path_table", calc_dirent_size(19)},
      {3, 2, "afid_to_ino_table", calc_dirent_size(17)},
      {uroot->inode, 3, "uroot", calc_dirent_size(5)},
  };
  std::vector<uint8_t> super_root;
  serialize_dirents(sr_dirents, super_root);

  std::vector<std::vector<uint8_t>> contents;
  contents.push_back(super_root);
  contents.push_back(inode_flt_pad);
  contents.push_back(apr_flt_pad);
  contents.push_back(afid_pad);
  std::vector<size_t> dir_content_idx;
  for (const InnerDir *d : dirs_pre) {
    std::vector<uint8_t> db;
    serialize_dirents(d->dirents, db);
    dir_content_idx.push_back(contents.size());
    contents.push_back(std::move(db));
  }
  contents.emplace_back(kBlockSize, 0); // trailing empty block

  const uint64_t sb_block = ((data_end / 0x40000ULL) * 4ULL) + 64ULL;
  const uint32_t inode_size = 0xA8u;
  const uint32_t inodes_per_block = kBlockSize / inode_size;
  const uint32_t inode_blocks =
      (inode_count + inodes_per_block - 1) / inodes_per_block;
  const uint64_t first_content_block = sb_block + 1 + inode_blocks;
  uint64_t total_blocks = first_content_block;
  for (const auto &c : contents)
    total_blocks += c.size() / kBlockSize;

  std::vector<uint64_t> content_offsets(contents.size());
  uint64_t blk = first_content_block;
  for (size_t i = 0; i < contents.size(); ++i) {
    content_offsets[i] = blk * kBlockSize;
    blk += contents[i].size() / kBlockSize;
  }

  struct InodeRec {
    uint32_t ino;
    bool is_dir;
    uint16_t mode;
    uint16_t nlink;
    uint32_t flags;
    uint64_t size;
    uint64_t logical_off;
    uint32_t afid;
    int32_t parent;
    int32_t dirent_off;
  };
  std::vector<InodeRec> nodes;
  nodes.push_back(
      {0, true, 0x416D, 1, 0x20010u, super_root.size(), content_offsets[0], 0, -1, -1});
  nodes.push_back({1, false, 0x816D, 1, 0x20010u, inode_flt_raw.size(),
                   content_offsets[1], 0, -1, -1});
  nodes.push_back({2, false, 0x816D, 1, 0x20010u, apr_flt_raw.size(),
                   content_offsets[2], 0, -1, -1});
  nodes.push_back({3, false, 0x816D, 1, 0x20010u, afid_raw.size(),
                   content_offsets[3], 0, -1, -1});
  uint32_t content_inodes = 0;
  for (size_t i = 0; i < dirs_pre.size(); ++i) {
    const InnerDir *d = dirs_pre[i];
    const bool is_root = (d == uroot);
    const bool sys = is_sce_sys_dir(d);
    const int32_t par = is_root ? -1 : static_cast<int32_t>(d->parent->inode);
    if (par >= 0)
      ++content_inodes;
    nodes.push_back({d->inode,
                     true,
                     static_cast<uint16_t>(sys ? 0x4168u : 0x416Du),
                     static_cast<uint16_t>(2 + d->subdirs.size() + (is_root ? 1 : 0)),
                     sys ? 0x20010u : 0x10u,
                     contents[dir_content_idx[i]].size(),
                     content_offsets[dir_content_idx[i]],
                     0,
                     par,
                     is_root ? -1 : d->dirent_offset});
  }
  uint32_t app_files = 0;
  for (const InnerFileNode *f : files_by_inode) {
    const bool sys = f->in_sce_sys();
    if (!sys)
      ++app_files;
    ++content_inodes;
    nodes.push_back({f->inode,
                     false,
                     static_cast<uint16_t>(sys ? 0x8168u : 0x816Du),
                     1,
                     0x10u | (f->is_exec ? 0x40u : 0x20u) | (sys ? 0x20000u : 0u),
                     f->size,
                     f->logical_offset,
                     f->afid,
                     static_cast<int32_t>(f->parent->inode),
                     f->dirent_offset});
  }

  out.metadata.assign((total_blocks - sb_block) * kBlockSize, 0);
  uint8_t *sb = out.metadata.data();
  wr_le64(sb, 2);
  wr_le64(sb + 8, 20130315);
  sb[0x1A] = 1;
  wr_le16(sb + 0x1C, 0x18);
  wr_le32(sb + 0x20, kBlockSize);
  wr_le64(sb + 0x28, 1);
  wr_le64(sb + 0x30, inode_count);
  wr_le64(sb + 0x38, total_blocks);
  wr_le64(sb + 0x40, inode_blocks);
  wr_le32(sb + 0x50, kBlockSize);
  wr_le32(sb + 0x54, 0x10);
  wr_le32(sb + 0x58, inode_blocks * kBlockSize);
  wr_le32(sb + 0x60, inode_blocks * kBlockSize);
  wr_le64(sb + 0xB0, inode_blocks);
  wr_le64(sb + 0xD8, sb_block + 1);
  if (inode_blocks > 1)
    std::memset(sb + 0xE0, 0xFF, 11u * 8u);
  sb[0x368] = 1;

  for (const auto &n : nodes) {
    const size_t off = kBlockSize +
                       (n.ino / inodes_per_block) * kBlockSize +
                       (n.ino % inodes_per_block) * inode_size;
    uint8_t *dst = out.metadata.data() + off;
    wr_le16(dst, n.mode);
    wr_le16(dst + 2, n.nlink);
    wr_le32(dst + 4, n.flags);
    wr_le64(dst + 8, n.size);
    wr_le64(dst + 0x10, n.size);
    wr_le64(dst + 0x60, n.logical_off);
    const int32_t fnum =
        (n.parent < 0 || n.is_dir) ? -1 : static_cast<int32_t>(n.afid);
    wr_le32(dst + 0x68, static_cast<uint32_t>(fnum));
    wr_le32(dst + 0x6C, static_cast<uint32_t>(n.parent));
    wr_le32(dst + 0x70, static_cast<uint32_t>(n.dirent_off));
  }

  size_t cpos = (1u + inode_blocks) * kBlockSize;
  for (const auto &c : contents) {
    std::memcpy(out.metadata.data() + cpos, c.data(), c.size());
    cpos += c.size();
  }

  out.files.reserve(afid_order.size());
  for (size_t i = 0; i < afid_order.size(); ++i) {
    out.files.push_back({ordered_items[i].rel_path,
                         ordered_items[i].abs_path,
                         afid_order[i]->size,
                         afid_order[i]->inode,
                         afid_order[i]->afid,
                         afid_order[i]->logical_offset,
                         afid_order[i]->is_exec,
                         afid_order[i]->in_sce_sys(),
                         ordered_items[i].inline_data,
                         ordered_items[i].stream_read});
  }
  out.data_end = data_end;
  out.metadata_offset = sb_block * kBlockSize;
  out.mount_size = total_blocks * kBlockSize;
  out.content_inodes = content_inodes;
  out.app_file_count = app_files;
  return true;
}

// ---- NapsLayoutBuilder ------------------------------------------------------
struct LayoutSpan {
  uint64_t logical = 0;
  uint32_t length = 0;
  uint64_t stored = 0;
};

std::vector<uint8_t> build_naps_layout(const std::vector<uint64_t> &file_starts,
                                       uint64_t data_end,
                                       uint64_t metadata_start,
                                       uint64_t mount_end,
                                       const std::vector<LayoutSpan> &spans,
                                       uint64_t stored_size) {
  struct Rec {
    bool is_run;
    bool is_term;
    uint32_t coff_start_mod;
    uint32_t coff_end_mod;
    uint32_t uoff;
    uint32_t clen_even_m1;
    uint8_t even;
    uint8_t odd;
    uint32_t tweak;
    uint32_t coff_256k;
  };
  constexpr uint64_t kMask18 = 0x3FFFFULL;
  constexpr size_t kRunInterval = 16;
  std::vector<Rec> recs;
  recs.reserve(spans.size() + spans.size() / kRunInterval + 4);
  std::unordered_map<uint32_t, uint32_t> first_of_ublock;
  int64_t prev_end = -1;
  for (const auto &s : spans) {
    const bool cont = (prev_end == static_cast<int64_t>(s.stored));
    const bool prev_is_run = !recs.empty() && recs.back().is_run;
    if (!prev_is_run && (!cont || (recs.size() % kRunInterval) == 0)) {
      recs.push_back({true, false, 0,
                      prev_end < 0 ? 0u : static_cast<uint32_t>(prev_end & kMask18),
                      0, 0, 0, 0, static_cast<uint32_t>(s.stored >> 16),
                      static_cast<uint32_t>(s.stored >> 18)});
    }
    const uint32_t ublk = static_cast<uint32_t>(s.logical >> 18);
    if (first_of_ublock.find(ublk) == first_of_ublock.end())
      first_of_ublock[ublk] = static_cast<uint32_t>(recs.size());
    const uint32_t even_len = std::min<uint32_t>(s.length, 0x20000u);
    const uint8_t odd = (s.length > 0x20000u) ? 1u : 0u;
    recs.push_back({false, false, static_cast<uint32_t>(s.stored & kMask18), 0,
                    static_cast<uint32_t>(s.logical & kMask18), even_len - 1u,
                    1u, odd, 0, 0});
    prev_end = static_cast<int64_t>(s.stored + s.length);
  }
  if ((recs.size() % kRunInterval) == 0) {
    recs.push_back({true, false, 0, static_cast<uint32_t>(prev_end & kMask18),
                    0, 0, 0, 0, 0, static_cast<uint32_t>(prev_end >> 18)});
  }
  const uint32_t term_idx = static_cast<uint32_t>(recs.size());
  recs.push_back({false, true, static_cast<uint32_t>(prev_end & kMask18), 0,
                  static_cast<uint32_t>(mount_end & kMask18), 0, 0, 0, 0, 0});

  const uint32_t num_ublocks =
      static_cast<uint32_t>((mount_end + kSpanSize - 1) >> 18);
  const uint32_t file_slots = static_cast<uint32_t>(file_starts.size() + 3);
  const uint32_t u2c_groups = (num_ublocks + 8u) >> 3;
  const uint32_t outer_blocks =
      static_cast<uint32_t>((stored_size + 0xFFFFULL) >> 16);

  std::vector<uint32_t> first(num_ublocks + 1, term_idx);
  for (int32_t u = static_cast<int32_t>(num_ublocks) - 1; u >= 0; --u) {
    auto it = first_of_ublock.find(static_cast<uint32_t>(u));
    first[u] = (it != first_of_ublock.end()) ? it->second : first[u + 1];
  }

  size_t pos = 16u + 8u * outer_blocks + 6u * file_slots;
  const size_t u2c_start = pos;
  pos += 10u * u2c_groups;
  const size_t rec_start = (pos + 7u) & ~7u;
  const size_t total = ((rec_start + 9u * recs.size() + 7u) & ~7u) + 8u;
  std::vector<uint8_t> layout(total, 0);

  const uint64_t word0 = static_cast<uint64_t>(file_slots - 1) |
                         (2ULL << 24) |
                         (static_cast<uint64_t>(num_ublocks) << 32);
  const uint64_t word1 = static_cast<uint64_t>(outer_blocks) |
                         (static_cast<uint64_t>(recs.size() - 2) << 24);
  wr_le64(layout.data(), word0);
  wr_le64(layout.data() + 8, word1);

  size_t fpos = 16u + 8u * outer_blocks;
  auto write_file = [&](uint64_t off, uint8_t type) {
    for (int k = 0; k < 5; ++k)
      layout[fpos + k] = static_cast<uint8_t>((off >> (8 * k)) & 0xFFu);
    layout[fpos + 5] = type;
    fpos += 6;
  };
  for (uint64_t fs : file_starts)
    write_file(fs, 0);
  write_file(data_end, 0);
  write_file(metadata_start, 0);
  write_file(mount_end, 0x40);

  for (uint32_t g = 0; g < u2c_groups; ++g) {
    const uint32_t base_idx = first[std::min(g * 8u, num_ublocks)];
    const size_t at = u2c_start + 10u * g;
    layout[at] = static_cast<uint8_t>(base_idx & 0xFFu);
    layout[at + 1] = static_cast<uint8_t>((base_idx >> 8) & 0xFFu);
    layout[at + 2] = static_cast<uint8_t>((base_idx >> 16) & 0xFFu);
    for (uint32_t j = 1; j < 8; ++j) {
      const uint32_t idx = first[std::min(g * 8u + j, num_ublocks)];
      const uint32_t delta = idx - base_idx;
      layout[at + 2 + j] = static_cast<uint8_t>(std::min(delta, 255u));
    }
  }

  for (size_t i = 0; i < recs.size(); ++i) {
    const Rec &r = recs[i];
    uint64_t lo = 0, hi = 0; // 72-bit value: lo = bits 0..63, hi = bits 64..71
    if (r.is_run) {
      lo = static_cast<uint64_t>(r.coff_end_mod) | (1ULL << 18) |
           (static_cast<uint64_t>(r.tweak) << 20) |
           (static_cast<uint64_t>(r.coff_256k) << 50);
      hi = static_cast<uint64_t>(r.coff_256k) >> 14;
    } else {
      lo = static_cast<uint64_t>(r.coff_start_mod) |
           (static_cast<uint64_t>(r.is_term ? 1 : 0) << 19) |
           (static_cast<uint64_t>(r.uoff) << 20) |
           (static_cast<uint64_t>(r.clen_even_m1) << 38) |
           (static_cast<uint64_t>(r.even) << 55) |
           (static_cast<uint64_t>(r.odd) << 58);
    }
    uint8_t *dst = layout.data() + rec_start + 9u * i;
    for (int k = 0; k < 8; ++k)
      dst[k] = static_cast<uint8_t>((lo >> (8 * k)) & 0xFFu);
    dst[8] = static_cast<uint8_t>(hi & 0xFFu);
  }
  return layout;
}

// ---- OuterPfsWriter ---------------------------------------------------------
class OuterPfsWriter {
public:
  OuterPfsWriter(int fd, uint64_t start_off, const uint8_t ekpfs[32],
                 const uint8_t seed[16])
      : fd_(fd), start_(start_off) {
    std::memcpy(seed_, seed, 16);
    uint8_t tweak_key[16]{}, data_key[16]{};
    pfs_gen_enc_key(ekpfs, seed, true, tweak_key, data_key);
    xts_ = std::make_unique<Aes128Xts>(data_key, tweak_key);
    batch_plain_.resize(kBatchBlocks * kBlockSize);
    batch_enc_.resize(kBatchBlocks * kBlockSize);
  }

  uint64_t image_bytes() const {
    return static_cast<uint64_t>(image_blocks_) * kBlockSize + fill_;
  }

  bool write_image(const uint8_t *data, size_t len) {
    while (len > 0) {
      const size_t take = std::min<size_t>(kBlockSize - fill_, len);
      std::memcpy(block_.data() + fill_, data, take);
      fill_ += take;
      data += take;
      len -= take;
      if (fill_ == kBlockSize) {
        if (!queue_image_block(image_blocks_++, block_.data()))
          return false;
        fill_ = 0;
      }
    }
    return true;
  }

  bool finish_image(uint64_t &out_stored_size) {
    if (fill_ > 0) {
      std::memset(block_.data() + fill_, 0, kBlockSize - fill_);
      if (!queue_image_block(image_blocks_++, block_.data()))
        return false;
      fill_ = 0;
    }
    if (!flush_batch())
      return false;
    out_stored_size = static_cast<uint64_t>(image_blocks_) * kBlockSize;
    return image_blocks_ > 0;
  }

  struct OuterInfo {
    uint64_t pfs_size = 0;
    uint32_t block_count = 0;
    uint32_t sb_index = 0;
    uint32_t image_blocks = 0;
    std::vector<uint8_t> digests;
    std::vector<uint32_t> crcs;
    std::vector<uint8_t> superblock;
  };

  bool complete(const std::vector<uint8_t> &layout, uint64_t logical_size,
                OuterInfo &out) {
    uint64_t stored_size = 0;
    if (!finish_image(stored_size))
      return false;
    const uint32_t img_blocks = image_blocks_;
    const uint32_t lay_blocks =
        static_cast<uint32_t>((layout.size() + kBlockSize - 1) / kBlockSize);
    const uint32_t sb_idx = img_blocks + lay_blocks;
    const uint32_t table_idx = sb_idx + 1;
    const uint32_t root_dir_idx = sb_idx + 2;
    const uint32_t flt_idx = sb_idx + 3;

    struct OuterFile {
      std::string name;
      uint32_t first;
      uint32_t count;
      uint64_t size;
      uint64_t logical;
      int32_t single = -1, top = -1, second = -1;
      uint32_t second_count = 0;
      std::vector<std::pair<uint32_t, std::array<uint8_t, 32>>> indirect_slots;
      std::vector<std::pair<uint32_t, std::vector<uint8_t>>> indirect_blocks;
    };
    std::vector<OuterFile> ofiles = {
        {"pfs_image.dat", 0, img_blocks, stored_size, logical_size, -1, -1, -1, 0, {}, {}},
        {"naps_pkg_layout.dat", img_blocks, lay_blocks, layout.size(),
         layout.size(), -1, -1, -1, 0, {}, {}},
    };
    constexpr uint32_t kDirect = 12;
    constexpr uint32_t kEntPerBlk = kBlockSize / 36u;
    uint32_t next = flt_idx + 1;
    for (auto &f : ofiles) {
      if (f.count > kDirect) {
        const uint32_t extra = f.count - kDirect;
        f.single = static_cast<int32_t>(next++);
        if (extra > kEntPerBlk) {
          const uint32_t rest = extra - kEntPerBlk;
          f.top = static_cast<int32_t>(next++);
          f.second_count = (rest + kEntPerBlk - 1) / kEntPerBlk;
          if (f.second_count > kEntPerBlk)
            return false;
          f.second = static_cast<int32_t>(next);
          next += f.second_count;
        }
      }
    }
    const uint32_t uroot_idx = next;
    const uint32_t total = uroot_idx + 1;

    // Emit layout blocks
    std::vector<uint8_t> blk(kBlockSize, 0);
    for (uint32_t i = 0; i < lay_blocks; ++i) {
      std::fill(blk.begin(), blk.end(), 0);
      const size_t take =
          std::min<size_t>(kBlockSize, layout.size() - i * kBlockSize);
      std::memcpy(blk.data(), layout.data() + i * kBlockSize, take);
      if (!emit(img_blocks + i, blk.data(), true, false))
        return false;
    }

    std::vector<uint8_t> root_dir, uroot_dir;
    serialize_dirents({{1, 2, "inode_flat_path_table", calc_dirent_size(21)},
                       {2, 3, "uroot", calc_dirent_size(5)}},
                      root_dir);
    root_dir.resize(kBlockSize, 0);
    serialize_dirents({{2, 4, ".", 24},
                       {2, 5, "..", 24},
                       {3, 2, "pfs_image.dat", calc_dirent_size(13)},
                       {4, 2, "naps_pkg_layout.dat", calc_dirent_size(19)}},
                      uroot_dir);
    uroot_dir.resize(kBlockSize, 0);

    std::vector<uint8_t> flt(kBlockSize, 0);
    wr_le32(flt.data(), 1);
    wr_le32(flt.data() + 4, 0x10);
    wr_le32(flt.data() + 8, 0x40);
    flt[0x20] = 0x7F;
    flt[0x21] = 'F';
    flt[0x22] = 'L';
    flt[0x23] = 'T';
    wr_le32(flt.data() + 0x2C, static_cast<uint32_t>(ofiles.size()));
    std::memcpy(flt.data() + 0x30, kFltHeaderSeed, 16);
    for (size_t i = 0; i < ofiles.size(); ++i) {
      wr_le64(flt.data() + 0x40 + i * 16, flat_path_hash(ofiles[i].name));
      wr_le64(flt.data() + 0x48 + i * 16,
              static_cast<uint64_t>(3 + i) |
                  (static_cast<uint64_t>(i) << 40));
    }

    for (auto &f : ofiles) {
      if (f.single < 0)
        continue;
      auto make_ent_blk = [&](uint32_t first_data, uint32_t n) {
        std::vector<uint8_t> b(kBlockSize, 0);
        for (uint32_t k = 0; k < n; ++k) {
          std::memcpy(b.data() + k * 36u,
                      digests_.data() + (f.first + first_data + k) * 32u, 32);
          wr_le32(b.data() + k * 36u + 32u, f.first + first_data + k);
        }
        return b;
      };
      const uint32_t extra = f.count - kDirect;
      auto single_b = make_ent_blk(kDirect, std::min(extra, kEntPerBlk));
      const auto single_sig = sha3_256(single_b.data(), single_b.size());
      f.indirect_slots.push_back({static_cast<uint32_t>(f.single), single_sig});
      f.indirect_blocks.push_back(
          {static_cast<uint32_t>(f.single), std::move(single_b)});
      if (f.top >= 0) {
        uint32_t done = kDirect + kEntPerBlk;
        std::vector<uint8_t> top_b(kBlockSize, 0);
        for (uint32_t s = 0; s < f.second_count; ++s) {
          const uint32_t n = std::min(kEntPerBlk, f.count - done);
          auto sec_b = make_ent_blk(done, n);
          done += n;
          const uint32_t idx = static_cast<uint32_t>(f.second) + s;
          const auto sec_sig = sha3_256(sec_b.data(), sec_b.size());
          std::memcpy(top_b.data() + s * 36u, sec_sig.data(), 32);
          wr_le32(top_b.data() + s * 36u + 32u, idx);
          f.indirect_blocks.push_back({idx, std::move(sec_b)});
        }
        const auto top_sig = sha3_256(top_b.data(), top_b.size());
        f.indirect_slots.push_back({static_cast<uint32_t>(f.top), top_sig});
        f.indirect_blocks.push_back(
            {static_cast<uint32_t>(f.top), std::move(top_b)});
      }
    }

    std::vector<uint8_t> table(kBlockSize, 0);
    constexpr size_t kDinodeS32Size = 0x2C8u;
    auto write_meta_inode = [&](size_t slot, uint16_t mode, uint16_t nlink,
                                uint32_t flags, uint64_t size, uint32_t bidx,
                                const std::array<uint8_t, 32> &sig) {
      uint8_t *p = table.data() + slot * kDinodeS32Size;
      wr_le16(p, mode);
      wr_le16(p + 2, nlink);
      wr_le32(p + 4, flags);
      wr_le64(p + 8, size);
      wr_le64(p + 0x10, size);
      wr_le32(p + 0x68, 1);
      std::memcpy(p + 0x6C, sig.data(), 32);
      wr_le32(p + 0x6C + 32, bidx);
    };
    write_meta_inode(0, 0x416Du, 1, 0x2000Cu, kBlockSize, root_dir_idx,
                     sha3_256(root_dir.data(), root_dir.size()));
    write_meta_inode(1, 0x816Du, 1, 0x2000Cu, 0x40u + ofiles.size() * 16u,
                     flt_idx, sha3_256(flt.data(), flt.size()));
    write_meta_inode(2, 0x416Du, 3, 0x000Cu, kBlockSize, uroot_idx,
                     sha3_256(uroot_dir.data(), uroot_dir.size()));
    for (size_t i = 0; i < ofiles.size(); ++i) {
      const auto &f = ofiles[i];
      uint8_t *p = table.data() + (3 + i) * kDinodeS32Size;
      wr_le16(p, 0x816Du);
      wr_le16(p + 2, 1);
      wr_le32(p + 4, 0x000Du);
      wr_le64(p + 8, f.size);
      wr_le64(p + 0x10, f.logical);
      wr_le32(p + 0x68, f.count);
      for (uint32_t j = 0; j < std::min(f.count, kDirect); ++j) {
        std::memcpy(p + 0x6C + j * 36u, digests_.data() + (f.first + j) * 32u,
                    32);
        wr_le32(p + 0x6C + j * 36u + 32u, f.first + j);
      }
      for (size_t j = 0; j < f.indirect_slots.size(); ++j) {
        std::memcpy(p + 0x6C + 12 * 36u + j * 36u,
                    f.indirect_slots[j].second.data(), 32);
        wr_le32(p + 0x6C + 12 * 36u + j * 36u + 32u,
                f.indirect_slots[j].first);
      }
    }

    std::vector<uint8_t> sb(kBlockSize, 0);
    wr_le64(sb.data(), 2);
    wr_le64(sb.data() + 8, 20130315);
    sb[0x1A] = 1;
    wr_le16(sb.data() + 0x1C, 0x0Du);
    wr_le32(sb.data() + 0x20, kBlockSize);
    wr_le64(sb.data() + 0x28, 1);
    wr_le64(sb.data() + 0x30, 3 + ofiles.size());
    wr_le64(sb.data() + 0x38, total);
    wr_le64(sb.data() + 0x40, 1);
    // ProsperoDinodeS64 at 0x58
    uint8_t *rt = sb.data() + 0x58;
    wr_le16(rt + 2, 1);
    wr_le64(rt + 8, kBlockSize);
    wr_le64(rt + 0x10, kBlockSize);
    wr_le32(rt + 0x68, 1);
    const auto table_sig = sha3_256(table.data(), table.size());
    std::memcpy(rt + 0x70, table_sig.data(), 32);
    wr_le64(rt + 0x70 + 32, table_idx);
    wr_le32(sb.data() + 0x36C, 1);
    std::memcpy(sb.data() + 0x370, seed_, 16);
    std::array<uint8_t, 0x5A0> icv_reg{};
    std::memcpy(icv_reg.data(), sb.data(), 0x5A0);
    std::memset(icv_reg.data() + 0x380, 0, 32);
    const auto icv = sha3_256(icv_reg.data(), icv_reg.size());
    std::memcpy(sb.data() + 0x380, icv.data(), 32);

    if (!emit(sb_idx, sb.data(), false, true) ||
        !emit(table_idx, table.data(), true, false) ||
        !emit(root_dir_idx, root_dir.data(), true, false) ||
        !emit(flt_idx, flt.data(), true, false))
      return false;
    for (const auto &f : ofiles) {
      for (const auto &ib : f.indirect_blocks) {
        if (!emit(ib.first, ib.second.data(), true, false))
          return false;
      }
    }
    if (!emit(uroot_idx, uroot_dir.data(), true, false))
      return false;

    digests_.resize(total * 32u);
    crcs_.resize(total);
    out.pfs_size = static_cast<uint64_t>(total) * kBlockSize;
    out.block_count = total;
    out.sb_index = sb_idx;
    out.image_blocks = img_blocks;
    out.digests = std::move(digests_);
    out.crcs = std::move(crcs_);
    out.superblock = std::move(sb);
    return true;
  }

private:
  static constexpr size_t kBatchBlocks = 64; // 4 MiB write batches

  bool queue_image_block(uint32_t idx, const uint8_t *plain) {
    if (batch_count_ == 0)
      batch_start_idx_ = idx;
    std::memcpy(batch_plain_.data() + batch_count_ * kBlockSize, plain,
                kBlockSize);
    ++batch_count_;
    if (batch_count_ == kBatchBlocks)
      return flush_batch();
    return true;
  }

  bool flush_batch() {
    if (batch_count_ == 0)
      return true;
    const uint32_t end_idx =
        batch_start_idx_ + static_cast<uint32_t>(batch_count_);
    if (end_idx * 32u > digests_.size()) {
      const size_t cap = static_cast<size_t>(end_idx) + 1024u;
      if (digests_.capacity() < cap * 32u)
        digests_.reserve(std::max(cap * 32u, digests_.capacity() * 2u));
      if (crcs_.capacity() < cap)
        crcs_.reserve(std::max(cap, crcs_.capacity() * 2u));
      digests_.resize(cap * 32u, 0);
      crcs_.resize(cap, 0);
    }

    auto process_range = [&](size_t b0, size_t b1) {
      for (size_t b = b0; b < b1; ++b) {
        const uint32_t idx = batch_start_idx_ + static_cast<uint32_t>(b);
        const uint8_t *src = batch_plain_.data() + b * kBlockSize;
        uint8_t *dst = batch_enc_.data() + b * kBlockSize;
        const auto dg = sha3_256(src, kBlockSize);
        std::memcpy(digests_.data() + idx * 32u, dg.data(), 32);
        std::memcpy(dst, src, kBlockSize);
        xts_->encrypt_unit(dst, kBlockSize, idx);
        crcs_[idx] = crc32c(dst, kBlockSize);
      }
    };

    const unsigned hw = std::thread::hardware_concurrency();
    const size_t nthreads =
        (batch_count_ >= 8)
            ? std::min<size_t>({batch_count_ / 2, hw ? hw : 2u, 4u})
            : 1u;
    if (nthreads <= 1) {
      process_range(0, batch_count_);
    } else {
      ensure_pool_started(nthreads - 1);
      const size_t step = (batch_count_ + nthreads - 1) / nthreads;
      std::function<void(size_t, size_t)> pool_task = process_range;
      {
        std::lock_guard<std::mutex> lk(pool_mu_);
        pool_fn_ = &pool_task;
        pool_step_ = step;
        pool_total_ = batch_count_;
        pool_pending_ = pool_workers_.size();
        ++pool_gen_;
      }
      pool_cv_.notify_all();
      process_range(0, std::min(batch_count_, step));
      std::unique_lock<std::mutex> lk(pool_mu_);
      pool_done_cv_.wait(lk, [&] { return pool_pending_ == 0; });
    }

    const size_t total_bytes = batch_count_ * kBlockSize;
    const uint64_t off =
        start_ + static_cast<uint64_t>(batch_start_idx_) * kBlockSize;
    batch_count_ = 0;
    return write_exact_fd(fd_, off, batch_enc_.data(), total_bytes);
  }

  bool emit(uint32_t idx, const uint8_t *plain, bool is_signed, bool is_sb) {
    if (!flush_batch())
      return false;
    if ((idx + 1u) * 32u > digests_.size()) {
      digests_.resize((idx + 1024u) * 32u, 0);
      crcs_.resize(idx + 1024u, 0);
    }
    const auto dg = sha3_256(plain, kBlockSize);
    std::memcpy(digests_.data() + idx * 32u, dg.data(), 32);
    const uint8_t *to_write = plain;
    if (!is_sb) {
      std::memcpy(enc_scratch_.data(), plain, kBlockSize);
      const uint64_t unit =
          is_signed ? (kSignedFlag | static_cast<uint64_t>(idx)) : idx;
      xts_->encrypt_unit(enc_scratch_.data(), kBlockSize, unit);
      to_write = enc_scratch_.data();
    }
    crcs_[idx] = crc32c(to_write, kBlockSize);
    return write_exact_fd(fd_, start_ + static_cast<uint64_t>(idx) * kBlockSize,
                          to_write, kBlockSize);
  }

  int fd_;
  uint64_t start_;
  uint8_t seed_[16]{};
  std::unique_ptr<Aes128Xts> xts_;
  std::array<uint8_t, kBlockSize> block_{};
  std::array<uint8_t, kBlockSize> enc_scratch_{};
  std::vector<uint8_t> batch_plain_;
  std::vector<uint8_t> batch_enc_;
  uint32_t batch_start_idx_ = 0;
  size_t batch_count_ = 0;
  size_t fill_ = 0;
  uint32_t image_blocks_ = 0;
  std::vector<uint8_t> digests_;
  std::vector<uint32_t> crcs_;

  std::mutex pool_mu_;
  std::condition_variable pool_cv_;
  std::condition_variable pool_done_cv_;
  std::vector<std::thread> pool_workers_;
  std::function<void(size_t, size_t)> const *pool_fn_ = nullptr;
  size_t pool_step_ = 0;
  size_t pool_total_ = 0;
  size_t pool_pending_ = 0;
  uint64_t pool_gen_ = 0;
  bool pool_stop_ = false;

  void ensure_pool_started(size_t want_workers) {
    if (!pool_workers_.empty())
      return;
    for (size_t w = 0; w < want_workers; ++w) {
      const size_t worker_slot = w + 1;
      pool_workers_.emplace_back([this, worker_slot]() {
        uint64_t seen_gen = 0;
        for (;;) {
          std::function<void(size_t, size_t)> const *fn = nullptr;
          size_t step = 0, total = 0;
          {
            std::unique_lock<std::mutex> lk(pool_mu_);
            pool_cv_.wait(lk, [&] { return pool_stop_ || pool_gen_ != seen_gen; });
            if (pool_stop_)
              return;
            seen_gen = pool_gen_;
            fn = pool_fn_;
            step = pool_step_;
            total = pool_total_;
          }
          const size_t b0 = worker_slot * step;
          if (fn && b0 < total) {
            (*fn)(b0, std::min(total, b0 + step));
          }
          std::lock_guard<std::mutex> lk(pool_mu_);
          if (pool_pending_ > 0 && --pool_pending_ == 0)
            pool_done_cv_.notify_one();
        }
      });
    }
  }

public:
  ~OuterPfsWriter() {
    {
      std::lock_guard<std::mutex> lk(pool_mu_);
      pool_stop_ = true;
    }
    pool_cv_.notify_all();
    for (auto &w : pool_workers_) {
      if (w.joinable())
        w.join();
    }
  }
};

// ---- Helpers for FinalImage + PlayGo + CNT ----------------------------------
uint32_t content_version_bcd(const std::string &ver) {
  if (ver.empty())
    return 0;
  uint32_t parts[3]{};
  size_t p = 0;
  int idx = 0;
  while (p <= ver.size() && idx < 3) {
    size_t dot = ver.find('.', p);
    if (dot == std::string::npos)
      dot = ver.size();
    const std::string seg = ver.substr(p, dot - p);
    const size_t max_d = (idx == 0) ? 2 : 3;
    if (seg.empty() || seg.size() > max_d)
      return 0;
    uint32_t v = 0;
    for (char c : seg) {
      if (c < '0' || c > '9')
        return 0;
      v = (v << 4) | static_cast<uint32_t>(c - '0');
    }
    parts[idx++] = v;
    if (dot == ver.size())
      break;
    p = dot + 1;
  }
  return (parts[0] << 24) | (parts[1] << 12) | parts[2];
}

std::vector<uint8_t> make_playgo_chunk(const std::string &cid,
                                       uint64_t img_size, uint64_t tail_size) {
  std::vector<uint8_t> d(0x1A0u, 0);
  std::memcpy(d.data(), "plgx", 4);
  wr_le16(d.data() + 4, 0x1000);
  wr_le16(d.data() + 8, 1);
  wr_le16(d.data() + 10, 1);
  wr_le16(d.data() + 14, 1);
  wr_le32(d.data() + 16, 0x1A0);
  wr_le16(d.data() + 22, 1);
  d[30] = 0x85;
  d[32] = 2;
  d[36] = 1;
  d[48] = 0x11;
  std::memset(d.data() + 56, 0xFF, 8);
  std::memcpy(d.data() + 0x40, cid.data(), std::min<size_t>(cid.size(), 36));
  auto ptr = [&](size_t at, uint32_t off, uint32_t sz) {
    wr_le32(d.data() + at, off);
    wr_le32(d.data() + at + 4, sz);
  };
  ptr(0xC0, 0x100, 0x20);
  ptr(0xC8, 0x120, 0x08);
  ptr(0xD0, 0x130, 1);
  ptr(0xD8, 0x140, 0x20);
  ptr(0xE0, 0x160, 0x20);
  ptr(0xE8, 0x180, 2);
  ptr(0xF0, 0x190, 12);
  d[0x100] = 0x80;
  d[0x102] = 3;
  d[0x104] = 2;
  d[0x108] = 0x11;
  wr_le64(d.data() + 0x110, 0xFFFFFFFFFFFFFFFFULL);
  wr_le32(d.data() + 0x124, 1);
  d[0x130] = 0; // empty chunk label matching official packages
  wr_le64(d.data() + 0x148, img_size);
  wr_le64(d.data() + 0x150, img_size);
  wr_le64(d.data() + 0x158, tail_size);
  wr_le64(d.data() + 0x160, 0x21);
  d[0x174] = 1;
  d[0x176] = 1;
  std::memcpy(d.data() + 0x190, "Scenario #0", 11);
  return d;
}

std::array<uint8_t, 20> sha1_digest(const uint8_t *data, size_t len) {
  auto rol32 = [](uint32_t v, int b) -> uint32_t {
    return (v << b) | (v >> (32 - b));
  };
  uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu,
           h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
  const uint64_t bit_len = static_cast<uint64_t>(len) * 8ULL;
  std::vector<uint8_t> msg(data, data + len);
  msg.push_back(0x80);
  while ((msg.size() % 64) != 56)
    msg.push_back(0);
  for (int i = 7; i >= 0; --i)
    msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[80]{};
    for (int i = 0; i < 16; ++i)
      w[i] = rd_be32(msg.data() + off + static_cast<size_t>(i) * 4);
    for (int i = 16; i < 80; ++i)
      w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
    for (int i = 0; i < 80; ++i) {
      uint32_t f = 0, k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const uint32_t temp = rol32(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol32(b, 30);
      b = a;
      a = temp;
    }
    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  }
  std::array<uint8_t, 20> out{};
  wr_be32(out.data() + 0, h0);
  wr_be32(out.data() + 4, h1);
  wr_be32(out.data() + 8, h2);
  wr_be32(out.data() + 12, h3);
  wr_be32(out.data() + 16, h4);
  return out;
}

bool is_complete_sce_version(const uint8_t *records, size_t len) {
  if (len == 0)
    return false;
  size_t off = 0;
  int count = 0;
  while (off < len) {
    if (len - off < 5 || records[off] != 0 || records[off + 1] != 0)
      return false;
    const uint16_t payload_sz = rd_le16(records + off + 2);
    const size_t rec_sz = static_cast<size_t>(payload_sz) + 4u;
    if (payload_sz < 18 || rec_sz > len - off || records[off + 4] != 8)
      return false;
    const size_t name_sz = static_cast<size_t>(payload_sz) - 17u;
    const uint8_t *name = records + off + 5;
    if (name_sz == 0 || name[name_sz - 1] != ':')
      return false;
    for (size_t i = 0; i < name_sz; ++i) {
      if (name[i] < 0x20 || name[i] > 0x7E)
        return false;
    }
    const size_t voff = off + 5 + name_sz;
    const size_t len1 = (voff < len) ? std::min<size_t>(8, len - voff) : 0;
    const size_t len2 =
        (voff + 8 < len) ? std::min<size_t>(8, len - (voff + 8)) : 0;
    if (len1 != len2 ||
        (len1 > 0 && std::memcmp(records + voff, records + voff + 8, len1) != 0))
      return false;
    off += rec_sz;
    ++count;
  }
  return count > 0;
}

uint64_t extract_self_sdk_version(const uint8_t *buf, size_t len) {
  if (len < 0x20)
    return 0;
  const uint32_t magic = rd_le32(buf);
  if (magic != 0x1D3D154Fu && magic != 0xEEF51454u)
    return 0;
  const uint64_t boundary = rd_le64(buf + 0x10);
  if (boundary < 0x20 || boundary > len)
    return 0;
  const size_t start =
      (boundary > 0x0Fu) ? static_cast<size_t>(boundary - 0x0Fu) : 0u;
  if (len - start > 1024u * 1024u)
    return 0;
  const size_t local_b = static_cast<size_t>(boundary) - start;
  const size_t max_bt = std::min<size_t>(0x0Fu, local_b);
  for (size_t bt = 0; bt <= max_bt; ++bt) {
    const uint8_t *recs = buf + start + local_b - bt;
    const size_t rlen = len - (start + local_b - bt);
    if (!is_complete_sce_version(recs, rlen))
      continue;
    uint64_t highest = 0;
    size_t off = 0;
    while (off < rlen) {
      const uint16_t payload_sz = rd_le16(recs + off + 2);
      const size_t voff = off + 5 + static_cast<size_t>(payload_sz) - 17u;
      if (voff + 8 <= rlen)
        highest = std::max(highest, rd_be64(recs + voff));
      off += static_cast<size_t>(payload_sz) + 4u;
    }
    return highest & 0xFFFF000000000000ULL;
  }
  return 0;
}

bool repair_self_bytes(std::vector<uint8_t> &buf) {
  if (buf.size() < 0x20)
    return false;
  const uint32_t magic = rd_le32(buf.data());
  const bool rewrite = (magic == 0x1D3D154Fu);
  if (!rewrite && magic != 0xEEF51454u)
    return false;
  bool changed = false;
  if (rewrite) {
    wr_le32(buf.data(), 0xEEF51454u);
    changed = true;
  }
  const uint64_t boundary = rd_le64(buf.data() + 0x10);
  if (boundary >= 0x20 && boundary <= buf.size()) {
    const size_t start =
        (boundary > 0x0Fu) ? static_cast<size_t>(boundary - 0x0Fu) : 0u;
    if (buf.size() - start <= 1024u * 1024u) {
      const size_t local_b = static_cast<size_t>(boundary) - start;
      const size_t max_bt = std::min<size_t>(0x0Fu, local_b);
      for (size_t bt = 0; bt <= max_bt; ++bt) {
        const size_t rec_off = start + local_b - bt;
        if (is_complete_sce_version(buf.data() + rec_off,
                                    buf.size() - rec_off)) {
          if (bt > 0) {
            buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(rec_off), bt,
                       0);
            changed = true;
          }
          break;
        }
      }
    }
  }
  return changed;
}

uint64_t playgo_rol64(uint64_t v, int bits) {
  return (v << bits) | (v >> (64 - bits));
}

void playgo_mix(uint64_t &a, uint64_t &b, uint64_t &c) {
  constexpr uint64_t kHashMix = 0x8000000080008081ULL;
  const uint64_t x = playgo_rol64(playgo_rol64(c ^ b, 5) ^ a, 53);
  const uint64_t y = playgo_rol64(playgo_rol64(c ^ a, 17) ^ b, 11);
  const uint64_t z = playgo_rol64(playgo_rol64(b ^ a, 1) ^ c, 59);
  a = (~y & z) ^ x ^ kHashMix;
  b = (~z & x) ^ y;
  c = (~x & y) ^ z;
}

uint64_t playgo_path_hash(const std::string &path, uint64_t seed, uint64_t key) {
  std::string upper = path;
  for (char &ch : upper) {
    if (ch >= 'a' && ch <= 'z')
      ch = static_cast<char>(ch - 0x20);
  }
  uint64_t a = seed, b = playgo_rol64(seed, 11), c = playgo_rol64(seed, 23);
  uint64_t tail = 0;
  if (!upper.empty()) {
    const size_t blocks = (upper.size() - 1) / 8;
    const size_t rest = (upper.size() - 1) % 8;
    for (size_t i = 0; i < blocks; ++i) {
      a ^= rd_le64(reinterpret_cast<const uint8_t *>(upper.data() + i * 8));
      playgo_mix(a, b, c);
    }
    const uint8_t *tb =
        reinterpret_cast<const uint8_t *>(upper.data() + blocks * 8);
    for (int i = static_cast<int>(rest); i >= 0; --i)
      tail = (tail << 8) | tb[i];
  }
  a = tail ^ a ^ key;
  playgo_mix(a, b, c);
  return a;
}

std::vector<uint8_t> make_playgo_ficm_mapped(const std::vector<uint16_t> &chunk_ids) {
  const uint32_t file_count = static_cast<uint32_t>(chunk_ids.size());
  const uint32_t tbl = file_count * 2u;
  std::vector<uint8_t> d(16u + tbl, 0);
  wr_le32(d.data(), 1);
  wr_le32(d.data() + 8, 16);
  wr_le32(d.data() + 12, tbl);
  for (uint32_t i = 0; i < file_count; ++i)
    wr_le16(d.data() + 16u + i * 2u, chunk_ids[i]);
  return d;
}

std::vector<uint8_t>
make_playgo_hash_table(const std::vector<InnerFilePlan> &files,
                       const std::unordered_map<std::string, uint16_t> &chunks,
                       std::vector<uint16_t> &out_chunk_ids) {
  constexpr uint64_t kSeed = 0x92CA8AAB26A24F51ULL;
  constexpr uint64_t kKey = 0x09BBB761A41BC44DULL;
  std::vector<std::pair<uint64_t, uint16_t>> pairs;
  pairs.reserve(files.size());
  for (const auto &pf : files) {
    if (pf.rel_path.empty())
      continue;
    uint16_t cid = 0;
    auto it = chunks.find(pf.rel_path);
    if (it != chunks.end())
      cid = it->second;
    pairs.push_back({playgo_path_hash(pf.rel_path, kSeed, kKey), cid});
  }
  std::sort(pairs.begin(), pairs.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  pairs.erase(
      std::unique(pairs.begin(), pairs.end(),
                  [](const auto &a, const auto &b) { return a.first == b.first; }),
      pairs.end());
  const uint32_t out_count = static_cast<uint32_t>(pairs.size());
  out_chunk_ids.resize(out_count);
  const uint32_t tbl = out_count * 8u;
  std::vector<uint8_t> d(0x38u + tbl, 0);
  wr_le32(d.data(), 1);
  wr_le32(d.data() + 4, 0x08000000u);
  wr_le32(d.data() + 8, 0x38u);
  wr_le32(d.data() + 12, tbl);
  d[0x18] = 0x7F;
  d[0x19] = 'F';
  d[0x1A] = 'L';
  d[0x1B] = 'T';
  wr_le32(d.data() + 0x24, out_count);
  wr_le64(d.data() + 0x28, kSeed);
  wr_le64(d.data() + 0x30, kKey);
  for (uint32_t i = 0; i < out_count; ++i) {
    wr_le64(d.data() + 0x38u + i * 8u, pairs[i].first);
    out_chunk_ids[i] = pairs[i].second;
  }
  return d;
}

bool build_install_archive(const std::string &cid, uint64_t stored_size,
                           const std::vector<uint8_t> *playgo_chunk,
                           const std::vector<uint8_t> *playgo_scenario,
                           const std::vector<uint8_t> &chunk_crcs,
                           std::vector<uint8_t> &out_zip) {
  mz_zip_archive zip{};
  if (!mz_zip_writer_init_heap(&zip, 0, 0))
    return false;
  auto add = [&](const std::string &name, const uint8_t *data, size_t len) {
    return mz_zip_writer_add_mem(&zip, name.c_str(), data, len,
                                 MZ_NO_COMPRESSION) != 0;
  };
  std::vector<uint8_t> desc(48, 0);
  const uint64_t dsz = stored_size >= 0x20000ULL ? (stored_size - 0x20000ULL) : 0;
  wr_le64(desc.data() + 0x10, dsz);
  wr_le64(desc.data() + 0x18, 0x3E9u);
  wr_le64(desc.data() + 0x20, dsz);
  wr_le64(desc.data() + 0x28, 0x20000u);

  bool ok = true;
  for (int id : {300, 301, 302, 308})
    ok = ok && add("common/etc/naps_meta_" + std::to_string(id) + ".dat",
                   desc.data(), desc.size());
  if (playgo_chunk && !playgo_chunk->empty())
    ok = ok && add("common/etc/playgo-chunk.dat", playgo_chunk->data(),
                   playgo_chunk->size());
  ok = ok && add("config/" + cid + "/playgo-chunk.crc", chunk_crcs.data(),
                 chunk_crcs.size());
  if (playgo_scenario && !playgo_scenario->empty())
    ok = ok && add("config/" + cid + "/playgo-scenario.json",
                   playgo_scenario->data(), playgo_scenario->size());

  void *buf = nullptr;
  size_t sz = 0;
  if (ok)
    ok = mz_zip_writer_finalize_heap_archive(&zip, &buf, &sz) != 0;
  if (ok && buf && sz > 0)
    out_zip.assign(static_cast<const uint8_t *>(buf),
                   static_cast<const uint8_t *>(buf) + sz);
  if (buf)
    mz_free(buf);
  mz_zip_writer_end(&zip);
  return ok;
}

} // namespace

Ps5PkgBuildResult build_ps5_fpkg(const Ps5PkgBuildOptions &opts,
                                 const Ps5PkgProgressCb &progress,
                                 std::atomic<bool> &cancel) {
  Ps5PkgBuildResult res{};
  auto report = [&](const std::string &stage, uint64_t done, uint64_t total,
                    const std::string &cur) {
    if (progress)
      progress(stage, done, total, cur);
  };

  if (opts.source_dir.empty() || opts.output_path.empty()) {
    res.error = "Source folder and output path are required";
    return res;
  }
  if (opts.passcode.size() != 32) {
    res.error = "Passcode must be 32 characters";
    return res;
  }

  report("Scanning source", 0, 0, opts.source_dir);
  std::vector<std::string> raw_dirs;
  std::vector<SourceItem> raw_files;
  std::unique_ptr<Ps5ImageSession> img_session;
  struct stat src_st {};
  if (::stat(opts.source_dir.c_str(), &src_st) != 0) {
    res.error = "Cannot access source path";
    return res;
  }
  if (S_ISREG(src_st.st_mode)) {
    img_session = open_ps5_image_session(opts.source_dir, res.error);
    if (!img_session)
      return res;
    for (const auto &e : img_session->entries()) {
      if (e.rel_path.empty())
        continue;
      const size_t sl = e.rel_path.find_last_of('/');
      const std::string base =
          (sl == std::string::npos) ? e.rel_path : e.rel_path.substr(sl + 1);
      if (is_fs_junk_name(base.c_str()))
        continue;
      if (is_excluded_dump_leftover(e.rel_path))
        continue;
      if (e.is_dir) {
        raw_dirs.push_back(e.rel_path);
      } else {
        bool mod = false;
        if (e.size >= 4 && e.read_at) {
          uint8_t m[4]{};
          if (e.read_at(0, m, 4)) {
            const uint32_t v = rd_le32(m);
            mod = (v == 0x1D3D154Fu || v == 0xEEF51454u || v == 0x464C457Fu);
          }
        }
        raw_files.push_back({e.rel_path, "", e.size, mod, {}, e.read_at});
      }
    }
  } else if (!collect_tree(opts.source_dir, "", raw_dirs, raw_files)) {
    res.error = "Cannot scan source directory";
    return res;
  }

  // Exclude Unreal <Project>/Saved when <Project>/Content/Paks exists.
  {
    std::vector<std::string> ue_saved_prefixes;
    for (const auto &d : raw_dirs) {
      const size_t sl = d.find('/');
      if (sl != std::string::npos &&
          iequals_ascii(d.substr(sl + 1), "Content/Paks")) {
        ue_saved_prefixes.push_back(d.substr(0, sl) + "/Saved");
      }
    }
    if (!ue_saved_prefixes.empty()) {
      auto is_ue_saved = [&](const std::string &p) {
        for (const auto &pref : ue_saved_prefixes) {
          if (iequals_ascii(p, pref.c_str()) ||
              starts_with_icase(p, (pref + "/").c_str()))
            return true;
        }
        return false;
      };
      raw_dirs.erase(
          std::remove_if(raw_dirs.begin(), raw_dirs.end(), is_ue_saved),
          raw_dirs.end());
      raw_files.erase(std::remove_if(raw_files.begin(), raw_files.end(),
                                     [&](const SourceItem &it) {
                                       return is_ue_saved(it.rel_path);
                                     }),
                      raw_files.end());
    }
  }

  for (const auto &f : raw_files) {
    if (iequals_ascii(f.rel_path, "ampr_zstd.index")) {
      res.error = "Source dump is ZSTD-packed (ampr_zstd.index); unpack AMPR "
                  "ZSTD before building PKG";
      return res;
    }
  }

  struct MetaSource {
    uint32_t id = 0;
    std::string abs_path;
    uint64_t size = 0;
    std::vector<uint8_t> data;
  };
  std::map<uint32_t, MetaSource> meta_map;
  std::vector<SourceItem> inner_items;
  for (const auto &f : raw_files) {
    if (f.rel_path.rfind("sce_sys/", 0) == 0) {
      uint32_t eid = 0;
      if (entry_id_of_sce_sys(f.rel_path.substr(8), eid)) {
        if (meta_map.find(eid) == meta_map.end()) {
          MetaSource ms{eid, f.abs_path, f.size, {}};
          if (ms.abs_path.empty() && f.stream_read) {
            if (f.size > 32ULL * 1024 * 1024) {
              res.error = "Metadata entry too large: " + f.rel_path;
              return res;
            }
            ms.data.resize(static_cast<size_t>(f.size));
            if (f.size > 0 && !f.stream_read(0, ms.data.data(), ms.data.size())) {
              res.error = "Failed reading " + f.rel_path + " from image";
              return res;
            }
          }
          meta_map[eid] = std::move(ms);
        }
        continue;
      }
      if (f.rel_path == "sce_sys/imagedigs.dat")
        continue;
    }
    inner_items.push_back(f);
  }
  if (meta_map.find(kIdParamJson) == meta_map.end()) {
    res.error = "Missing sce_sys/param.json in source folder";
    return res;
  }
  if (inner_items.empty()) {
    res.error = "Source folder has no inner game/app files";
    return res;
  }

  std::vector<uint8_t> param_bytes = meta_map[kIdParamJson].data;
  if (param_bytes.empty() &&
      !read_file_all(meta_map[kIdParamJson].abs_path, param_bytes)) {
    res.error = "Cannot read sce_sys/param.json";
    return res;
  }
  std::string cid = opts.content_id;
  std::string content_ver;
  bool upgradable = false;
  bool is_app_pkg = true;
  {
    max_cjson::Root root(reinterpret_cast<const char *>(param_bytes.data()),
                         param_bytes.size());
    if (!root || !cJSON_IsObject(root.get())) {
      res.error = "Invalid sce_sys/param.json";
      return res;
    }
    bool mutated = false;
    if (!opts.content_id.empty()) {
      cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "contentId");
      cJSON_AddStringToObject(root.get(), "contentId", opts.content_id.c_str());
      mutated = true;
    }
    if (!opts.version_override.empty()) {
      cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "contentVersion");
      cJSON_AddStringToObject(root.get(), "contentVersion",
                              opts.version_override.c_str());
      mutated = true;
    }
    if (!opts.title_override.empty()) {
      cJSON *lp = cJSON_GetObjectItemCaseSensitive(root.get(), "localizedParameters");
      if (!lp || !cJSON_IsObject(lp)) {
        cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "localizedParameters");
        lp = cJSON_AddObjectToObject(root.get(), "localizedParameters");
      }
      cJSON *en = cJSON_GetObjectItemCaseSensitive(lp, "en-US");
      if (!en || !cJSON_IsObject(en)) {
        cJSON_DeleteItemFromObjectCaseSensitive(lp, "en-US");
        en = cJSON_AddObjectToObject(lp, "en-US");
      }
      cJSON_DeleteItemFromObjectCaseSensitive(en, "titleName");
      cJSON_AddStringToObject(en, "titleName", opts.title_override.c_str());
      mutated = true;
    }
    if (opts.category_override == "gd" || opts.category_override == "gp" ||
        opts.category_override == "ac") {
      const int cat_type = (opts.category_override == "gp")
                               ? 1
                               : (opts.category_override == "ac" ? 2 : 0);
      cJSON_DeleteItemFromObjectCaseSensitive(root.get(),
                                              "applicationCategoryType");
      cJSON_AddNumberToObject(root.get(), "applicationCategoryType", cat_type);
      mutated = true;
    }
    if (!opts.target_content_id.empty()) {
      cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "targetContentId");
      cJSON_AddStringToObject(root.get(), "targetContentId",
                              opts.target_content_id.c_str());
      mutated = true;
    }
    if (!opts.required_fw_override.empty()) {
      std::string fw_hex = opts.required_fw_override;
      if (fw_hex.rfind("0x", 0) != 0 && fw_hex.rfind("0X", 0) != 0) {
        std::string digits;
        for (char c : fw_hex) {
          if (c >= '0' && c <= '9')
            digits.push_back(c);
        }
        if (digits.size() >= 4)
          fw_hex = "0x" + digits.substr(0, 4) + "0000";
      }
      if (fw_hex.rfind("0x", 0) == 0 || fw_hex.rfind("0X", 0) == 0) {
        cJSON_DeleteItemFromObjectCaseSensitive(
            root.get(), "requiredSystemSoftwareVersion");
        cJSON_AddStringToObject(root.get(), "requiredSystemSoftwareVersion",
                                fw_hex.c_str());
        mutated = true;
      }
    }
    // Hardening from PSVIETHOA-FPKG-Builder ParamJsonPatch:
    // normalize applicationDrmType -> "standard", clear versionFileUri,
    // and strip unknown SDK keys (e.g. flexContent).
    if (const char *d =
            max_cjson::string_item(root.get(), "applicationDrmType")) {
      if (std::string(d) != "standard") {
        cJSON_DeleteItemFromObjectCaseSensitive(root.get(),
                                                "applicationDrmType");
        cJSON_AddStringToObject(root.get(), "applicationDrmType", "standard");
        mutated = true;
      }
    }
    if (const char *uri =
            max_cjson::string_item(root.get(), "versionFileUri")) {
      if (uri[0] != '\0') {
        cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "versionFileUri");
        cJSON_AddStringToObject(root.get(), "versionFileUri", "");
        mutated = true;
      }
    }
    if (cJSON_HasObjectItem(root.get(), "flexContent")) {
      cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "flexContent");
      mutated = true;
    }
    // Extract sdkVersion from eboot.bin .sceversion trailer if missing/zero.
    {
      const char *cur_sdk = max_cjson::string_item(root.get(), "sdkVersion");
      const bool sdk_zero =
          (!cur_sdk || cur_sdk[0] == '\0' ||
           std::strtoull(cur_sdk, nullptr, 0) == 0ULL);
      if (sdk_zero) {
        for (const auto &it : inner_items) {
          if (iequals_ascii(it.rel_path, "eboot.bin") &&
              it.size >= 0x20 && it.size <= 128ULL * 1024 * 1024) {
            std::vector<uint8_t> eb;
            bool ok = false;
            if (!it.abs_path.empty())
              ok = read_file_all(it.abs_path, eb);
            else if (it.stream_read) {
              eb.resize(static_cast<size_t>(it.size));
              ok = it.stream_read(0, eb.data(), eb.size());
            }
            if (ok) {
              const uint64_t sv = extract_self_sdk_version(eb.data(), eb.size());
              if (sv != 0) {
                char sbuf[16]{};
                std::snprintf(sbuf, sizeof(sbuf), "0x%08llX",
                              static_cast<unsigned long long>((sv >> 32) &
                                                              0xFFFFFFFFULL));
                cJSON_DeleteItemFromObjectCaseSensitive(root.get(),
                                                        "sdkVersion");
                cJSON_AddStringToObject(root.get(), "sdkVersion", sbuf);
                mutated = true;
              }
            }
            break;
          }
        }
      }
    }
    // Lower requiredSystemSoftwareVersion to sdkVersion major.minor if higher.
    {
      const char *cur_sdk = max_cjson::string_item(root.get(), "sdkVersion");
      const char *cur_req =
          max_cjson::string_item(root.get(), "requiredSystemSoftwareVersion");
      if (cur_sdk && cur_req && cur_sdk[0] && cur_req[0]) {
        const uint64_t sdk_v = std::strtoull(cur_sdk, nullptr, 0);
        const uint64_t req_v = std::strtoull(cur_req, nullptr, 0);
        const uint64_t mask =
            (sdk_v > 0xFFFFFFFFULL) ? 0xFFFF000000000000ULL : 0xFFFF0000ULL;
        const uint64_t target = sdk_v & mask;
        if (target != 0 && req_v > target) {
          char rbuf[24]{};
          if (sdk_v > 0xFFFFFFFFULL) {
            std::snprintf(rbuf, sizeof(rbuf), "0x%016llX",
                          static_cast<unsigned long long>(target));
          } else {
            std::snprintf(rbuf, sizeof(rbuf), "0x%08llX",
                          static_cast<unsigned long long>(target));
          }
          cJSON_DeleteItemFromObjectCaseSensitive(
              root.get(), "requiredSystemSoftwareVersion");
          cJSON_AddStringToObject(root.get(), "requiredSystemSoftwareVersion",
                                  rbuf);
          mutated = true;
        }
      }
    }
    // Auto-size attributePub for >151 GiB / >182 GiB packages.
    {
      uint64_t unpacked = 0;
      for (const auto &it : inner_items)
        unpacked += it.size;
      const uint64_t est =
          unpacked + std::max<uint64_t>(512ULL * 1024 * 1024, unpacked / 100) +
          static_cast<uint64_t>(inner_items.size()) * 4096ULL;
      int want_pub = 0;
      if (est > 195878191104ULL)
        want_pub = 2;
      else if (est > 162514599936ULL)
        want_pub = 1;
      if (want_pub > 0) {
        cJSON *ap = cJSON_GetObjectItemCaseSensitive(root.get(), "attributePub");
        const int cur_pub = (ap && cJSON_IsNumber(ap)) ? ap->valueint : 0;
        if (cur_pub < want_pub) {
          cJSON_DeleteItemFromObjectCaseSensitive(root.get(), "attributePub");
          cJSON_AddNumberToObject(root.get(), "attributePub", want_pub);
          mutated = true;
        }
      }
    }
    if (mutated) {
      char *printed = cJSON_PrintUnformatted(root.get());
      if (printed) {
        const size_t plen = std::strlen(printed);
        param_bytes.assign(reinterpret_cast<const uint8_t *>(printed),
                           reinterpret_cast<const uint8_t *>(printed) + plen);
        std::free(printed);
        meta_map[kIdParamJson].data = param_bytes;
        meta_map[kIdParamJson].size = param_bytes.size();
      }
    }
    if (cid.empty()) {
      if (const char *c = max_cjson::string_item(root.get(), "contentId"))
        cid = c;
    }
    if (const char *v = max_cjson::string_item(root.get(), "contentVersion"))
      content_ver = v;
    if (const char *d =
            max_cjson::string_item(root.get(), "applicationDrmType")) {
      upgradable = (std::string(d) == "upgradable");
    }
    if (const char *cat =
            max_cjson::string_item(root.get(), "applicationCategoryType")) {
      is_app_pkg = (std::string(cat) == "gd" || std::string(cat) == "gp" ||
                    std::string(cat) == "0" || std::string(cat).empty());
    }
  }
  if (cid.size() != 36) {
    res.error = "Content ID must be 36 characters (check param.json)";
    return res;
  }
  res.content_id = cid;

  if (!validate_inner_name_rules(inner_items, raw_dirs, res.error))
    return res;

  // Optional in-memory PS5 Backport (downgrade param.json + ELF/FSELF SDK).
  if (!opts.backport_fw.empty()) {
    max::daemon::backport::BackportTarget bp_tgt{};
    if (max::daemon::backport::resolve_backport_target(opts.backport_fw, 0,
                                                       bp_tgt)) {
      bool pj_mod = false;
      auto pj_it = meta_map.find(kIdParamJson);
      if (pj_it != meta_map.end() && !pj_it->second.data.empty()) {
        if (max::daemon::backport::patch_param_json_bytes(
                pj_it->second.data, bp_tgt, pj_mod) &&
            pj_mod) {
          pj_it->second.size = pj_it->second.data.size();
        }
      }
      for (auto &it : inner_items) {
        if (!it.is_module || it.size > 128ULL * 1024 * 1024)
          continue;
        std::vector<uint8_t> bin;
        bool loaded = false;
        if (!it.inline_data.empty()) {
          bin = it.inline_data;
          loaded = true;
        } else if (!it.abs_path.empty()) {
          loaded = read_file_all(it.abs_path, bin);
        } else if (it.stream_read) {
          bin.resize(static_cast<size_t>(it.size));
          loaded = (it.size == 0) ||
                   it.stream_read(0, bin.data(), bin.size());
        }
        if (loaded) {
          bool bin_mod = false;
          if (max::daemon::backport::patch_ps5_binary_sdk(bin, bp_tgt,
                                                          bin_mod) &&
              bin_mod) {
            it.inline_data = std::move(bin);
            it.abs_path.clear();
            it.stream_read = nullptr;
            it.size = it.inline_data.size();
          }
        }
      }
    }
  }

  // Auto-sign loose unencrypted 64-bit ELFs (\x7FELF) to PS5 FSELF in memory.
  if (opts.auto_sign_elf) {
    for (auto &it : inner_items) {
      if (!it.is_module || !it.inline_data.empty() ||
          it.size > 128ULL * 1024 * 1024) {
        continue;
      }
      std::vector<uint8_t> elf_bytes;
      bool loaded = false;
      if (!it.abs_path.empty()) {
        loaded = read_file_all(it.abs_path, elf_bytes);
      } else if (it.stream_read) {
        elf_bytes.resize(static_cast<size_t>(it.size));
        loaded = (it.size == 0) ||
                 it.stream_read(0, elf_bytes.data(), elf_bytes.size());
      }
      if (loaded && is_raw_elf_bytes(elf_bytes.data(), elf_bytes.size())) {
        std::vector<uint8_t> fself_bytes;
        if (make_ps5_fself(elf_bytes, fself_bytes)) {
          it.inline_data = std::move(fself_bytes);
          it.size = it.inline_data.size();
        }
      } else if (loaded && repair_self_bytes(elf_bytes)) {
        it.inline_data = std::move(elf_bytes);
        it.abs_path.clear();
        it.stream_read = nullptr;
        it.size = it.inline_data.size();
      }
    }
  }

  // Generate missing sce_sys/keystone for Applications.
  if (opts.auto_keystone && is_app_pkg) {
    const bool has_ks = std::any_of(
        inner_items.begin(), inner_items.end(),
        [](const SourceItem &it) { return it.rel_path == "sce_sys/keystone"; });
    if (!has_ks) {
      auto ks = create_ps5_keystone(opts.passcode);
      inner_items.push_back(
          {"sce_sys/keystone", "", ks.size(), false, std::move(ks), {}});
    }
  }

  // PlayGo multi-chunk EmptyChunkFillers & all-chunks-initial scenario fix.
  std::unordered_map<std::string, uint16_t> explicit_chunk_map;
  {
    auto is_valid_flt = [](const std::vector<uint8_t> &d, uint32_t &fcount) {
      if (d.size() < 0x38u || rd_le32(d.data()) != 1u ||
          rd_le32(d.data() + 8) != 0x38u ||
          std::memcmp(d.data() + 0x18, "\x7f" "FLT", 4) != 0)
        return false;
      fcount = rd_le32(d.data() + 0x24);
      const uint32_t tbl = rd_le32(d.data() + 12);
      return tbl == fcount * 8u && d.size() == 0x38u + tbl;
    };
    auto is_valid_ficm = [](const std::vector<uint8_t> &d, uint32_t fcount) {
      return d.size() >= 16u && rd_le32(d.data()) == 1u &&
             rd_le32(d.data() + 8) == 16u &&
             rd_le32(d.data() + 12) == fcount * 2u &&
             d.size() == 16u + fcount * 2u;
    };
    auto load_meta = [&](uint32_t id) -> std::vector<uint8_t> * {
      auto it = meta_map.find(id);
      if (it == meta_map.end())
        return nullptr;
      if (it->second.data.empty() && !it->second.abs_path.empty())
        (void)read_file_all(it->second.abs_path, it->second.data);
      return &it->second.data;
    };
    if (auto *pg = load_meta(kIdPlayGoChunk);
        pg && pg->size() >= 0x100u && std::memcmp(pg->data(), "plgx", 4) == 0) {
      const uint16_t nchunks = rd_le16(pg->data() + 0x0A);
      if (nchunks > 1 && nchunks <= 255) {
        std::vector<bool> chunk_has_data(nchunks, false);
        uint32_t flt_count = 0;
        auto *ht = load_meta(kIdPlayGoHashTable);
        auto *fc = load_meta(kIdPlayGoFicm);
        if (ht && fc && is_valid_flt(*ht, flt_count) &&
            is_valid_ficm(*fc, flt_count)) {
          const uint64_t seed = rd_le64(ht->data() + 0x28);
          const uint64_t key = rd_le64(ht->data() + 0x30);
          std::unordered_map<uint64_t, uint16_t> h2c;
          h2c.reserve(flt_count);
          for (uint32_t i = 0; i < flt_count; ++i) {
            h2c[rd_le64(ht->data() + 0x38u + i * 8u)] =
                rd_le16(fc->data() + 16u + i * 2u);
          }
          for (const auto &it : inner_items) {
            if (it.size == 0)
              continue;
            const uint64_t h = playgo_path_hash(it.rel_path, seed, key);
            auto hit = h2c.find(h);
            const uint16_t c = (hit != h2c.end()) ? hit->second : 0u;
            if (c < nchunks) {
              chunk_has_data[c] = true;
              explicit_chunk_map[it.rel_path] = c;
            }
          }
        } else {
          for (const auto &it : inner_items) {
            if (it.size > 0) {
              chunk_has_data[0] = true;
              break;
            }
          }
        }
        bool added_filler = false;
        for (uint16_t c = 0; c < nchunks; ++c) {
          if (chunk_has_data[c])
            continue;
          char fname[32]{};
          std::snprintf(fname, sizeof(fname), "playgo-chunks/%03u.bin", c);
          std::vector<uint8_t> z(1024u * 1024u, 0);
          inner_items.push_back(
              {fname, "", z.size(), false, std::move(z), {}});
          explicit_chunk_map[fname] = c;
          added_filler = true;
        }
        if (added_filler) {
          // Force regeneration of FLT/FICM with the new filler files mapped.
          meta_map.erase(kIdPlayGoHashTable);
          meta_map.erase(kIdPlayGoFicm);
        }
      }
      // Patch playgo-scenario.json (0x3000) so all scenarios list all chunks.
      if (nchunks > 1) {
        if (auto *sc = load_meta(0x3000u); sc && !sc->empty()) {
          max_cjson::Root sroot(reinterpret_cast<const char *>(sc->data()),
                                sc->size());
          if (sroot && cJSON_IsObject(sroot.get())) {
            cJSON *arr =
                cJSON_GetObjectItemCaseSensitive(sroot.get(), "scenarios");
            if (arr && cJSON_IsArray(arr)) {
              bool smod = false;
              cJSON *item = nullptr;
              cJSON_ArrayForEach(item, arr) {
                if (!cJSON_IsObject(item))
                  continue;
                cJSON *ch = cJSON_GetObjectItemCaseSensitive(item, "chunks");
                if (!ch || cJSON_GetArraySize(ch) != nchunks) {
                  cJSON_DeleteItemFromObjectCaseSensitive(item, "chunks");
                  cJSON *nch = cJSON_AddArrayToObject(item, "chunks");
                  for (uint16_t c = 0; c < nchunks; ++c)
                    cJSON_AddItemToArray(nch, cJSON_CreateNumber(c));
                  smod = true;
                }
              }
              if (smod) {
                char *sp = cJSON_PrintUnformatted(sroot.get());
                if (sp) {
                  sc->assign(reinterpret_cast<const uint8_t *>(sp),
                             reinterpret_cast<const uint8_t *>(sp) +
                                 std::strlen(sp));
                  std::free(sp);
                  meta_map[0x3000u].abs_path.clear();
                  meta_map[0x3000u].size = sc->size();
                }
              }
            }
          }
        }
      }
    }
  }

  // Generate missing sce_sys/playgo-scenario.json (0x3000).
  if (meta_map.find(0x3000u) == meta_map.end()) {
    static constexpr const char kScenarioJson[] =
        "{\"scenarioCount\":1,\"defaultScenarioId\":0,"
        "\"scenarios\":[{\"id\":0,\"type\":\"single\",\"chunks\":[0]}]}";
    std::vector<uint8_t> sc(
        kScenarioJson, kScenarioJson + sizeof(kScenarioJson) - 1);
    meta_map[0x3000u] = {0x3000u, "", sc.size(), std::move(sc)};
  }

  // Always write sce_sys/pfs-version.dat (10 bytes NN.NNN.NNN) from param.json.
  inner_items.erase(
      std::remove_if(inner_items.begin(), inner_items.end(),
                     [](const SourceItem &it) {
                       return it.rel_path == "sce_sys/pfs-version.dat";
                     }),
      inner_items.end());
  {
    const std::string pfs_ver = normalize_pfs_content_version(content_ver);
    std::vector<uint8_t> ver_bytes(pfs_ver.begin(), pfs_ver.end());
    inner_items.push_back({"sce_sys/pfs-version.dat", "", ver_bytes.size(),
                           false, std::move(ver_bytes), {}});
  }

  // Convert PNG media (icon0/pic0/pic1/pic2 + localized variants) to BC7 DDS
  // when the corresponding .dds CNT entry is missing.
  {
    auto try_gen_dds = [&](uint32_t png_id, uint32_t dds_id) {
      if (meta_map.find(dds_id) != meta_map.end())
        return;
      auto pit = meta_map.find(png_id);
      if (pit == meta_map.end())
        return;
      std::vector<uint8_t> png_bytes;
      if (!pit->second.data.empty())
        png_bytes = pit->second.data;
      else if (!read_file_all(pit->second.abs_path, png_bytes))
        return;
      std::vector<uint8_t> dds_bytes;
      std::string dds_err;
      if (encode_png_to_dds(png_bytes.data(), png_bytes.size(), dds_bytes,
                            dds_err)) {
        meta_map[dds_id] = {dds_id, "", dds_bytes.size(), std::move(dds_bytes)};
      }
    };
    try_gen_dds(0x1200u, 0x1280u); // icon0.png -> icon0.dds
    try_gen_dds(0x1220u, 0x12A0u); // pic0.png -> pic0.dds
    try_gen_dds(0x1006u, 0x12C0u); // pic1.png -> pic1.dds
    try_gen_dds(0x2040u, 0x2060u); // pic2.png -> pic2.dds
    for (uint32_t n = 0; n <= 30; ++n) {
      try_gen_dds(0x1201u + n, 0x1281u + n); // icon0_NN.png -> icon0_NN.dds
      try_gen_dds(0x1241u + n, 0x12C1u + n); // pic1_NN.png -> pic1_NN.dds
    }
  }

  std::sort(inner_items.begin(), inner_items.end(),
            [](const SourceItem &a, const SourceItem &b) {
              auto rank = [](const std::string &p) {
                if (p == "sce_sys/keystone")
                  return 0;
                if (p.rfind("sce_sys/", 0) == 0)
                  return 1;
                return 2;
              };
              const int ra = rank(a.rel_path), rb = rank(b.rel_path);
              if (ra != rb)
                return ra < rb;
              return a.rel_path < b.rel_path;
            });

  InnerPlanResult plan;
  if (!plan_inner_image(inner_items, raw_dirs, plan, res.error))
    return res;

  uint8_t seed[16]{};
  fill_random_bytes(seed, 16, opts.deterministic_zero_seed);
  const auto ekpfs = compute_pkg_key(cid, opts.passcode, 1);

  const std::string part_path = opts.output_path + ".part";
  const int out_fd = ::open(part_path.c_str(), O_CREAT | O_RDWR | O_TRUNC, 0644);
  if (out_fd < 0) {
    res.error = "Cannot create output file";
    return res;
  }
  auto cleanup_part = [&]() {
    ::close(out_fd);
    (void)::unlink(part_path.c_str());
  };

  // Reserve FIH 64 KB header
  std::vector<uint8_t> zeros_hdr(kFihSize, 0);
  if (!write_exact_fd(out_fd, 0, zeros_hdr.data(), zeros_hdr.size())) {
    res.error = "Failed writing FIH placeholder";
    cleanup_part();
    return res;
  }

  OuterPfsWriter outer_writer(out_fd, kFihSize, ekpfs.data(), seed);
  std::vector<LayoutSpan> spans;
  std::vector<uint64_t> file_starts;
  std::vector<uint8_t> io_buf(kSpanSize);
  uint64_t processed = 0;

  auto emit_segment = [&](uint64_t logical_start, uint64_t length, bool align_raw,
                          const std::function<bool(uint64_t, uint8_t *, size_t)> &rd,
                          const std::string &cur_name) -> bool {
    if (length == 0)
      return true;
    if (align_raw) {
      const uint64_t mod = outer_writer.image_bytes() % kBlockSize;
      if (mod != 0) {
        const size_t pad = static_cast<size_t>(kBlockSize - mod);
        std::vector<uint8_t> z(pad, 0);
        if (!outer_writer.write_image(z.data(), pad))
          return false;
      }
    }
    uint64_t done = 0;
    while (done < length) {
      if (cancel.load(std::memory_order_acquire))
        return false;
      const uint64_t ublk_rem =
          kSpanSize - ((logical_start + done) & (kSpanSize - 1u));
      const uint32_t take = static_cast<uint32_t>(
          std::min<uint64_t>({kSpanSize, ublk_rem, length - done}));
      if (!rd(done, io_buf.data(), take))
        return false;
      const uint64_t stored_at = outer_writer.image_bytes();
      if (!outer_writer.write_image(io_buf.data(), take))
        return false;
      spans.push_back({logical_start + done, take, stored_at});
      done += take;
      processed += take;
      report("Writing Outer PFS", processed, plan.mount_size, cur_name);
    }
    return true;
  };

  uint64_t logical = 0;
  for (const auto &pf : plan.files) {
    if (pf.logical_offset > logical) {
      file_starts.push_back(logical);
      if (!emit_segment(logical, pf.logical_offset - logical, false,
                        [](uint64_t, uint8_t *dst, size_t n) {
                          std::memset(dst, 0, n);
                          return true;
                        },
                        "")) {
        res.error = cancel.load() ? "Cancelled" : "Failed writing padding";
        cleanup_part();
        return res;
      }
    }
    file_starts.push_back(pf.logical_offset);
    const bool raw = pf.is_exec || pf.in_sce_sys;
    if (pf.size > 0) {
      bool ok = false;
      if (!pf.inline_data.empty()) {
        ok = emit_segment(
            pf.logical_offset, pf.size, raw,
            [&pf](uint64_t off, uint8_t *dst, size_t n) {
              if (off > pf.inline_data.size() || n > pf.inline_data.size() - off)
                return false;
              std::memcpy(dst, pf.inline_data.data() + off, n);
              return true;
            },
            pf.rel_path);
      } else if (pf.stream_read) {
        ok = emit_segment(pf.logical_offset, pf.size, raw, pf.stream_read,
                          pf.rel_path);
      } else {
        const int sfd = ::open(pf.abs_path.c_str(), O_RDONLY);
        if (sfd < 0) {
          res.error = "Cannot open source file: " + pf.rel_path;
          cleanup_part();
          return res;
        }
        ok = emit_segment(
            pf.logical_offset, pf.size, raw,
            [sfd](uint64_t off, uint8_t *dst, size_t n) {
              return read_exact_fd(sfd, off, dst, n);
            },
            pf.rel_path);
        ::close(sfd);
      }
      if (!ok) {
        res.error = cancel.load() ? "Cancelled" : ("Failed reading " + pf.rel_path);
        cleanup_part();
        return res;
      }
    }
    logical = pf.logical_offset + pf.size;
  }

  if (!emit_segment(plan.data_end, plan.metadata_offset - plan.data_end, false,
                    [](uint64_t, uint8_t *dst, size_t n) {
                      std::memset(dst, 0, n);
                      return true;
                    },
                    "PFS metadata") ||
      !emit_segment(plan.metadata_offset, plan.mount_size - plan.metadata_offset,
                    false,
                    [&](uint64_t off, uint8_t *dst, size_t n) {
                      std::memcpy(dst, plan.metadata.data() + off, n);
                      return true;
                    },
                    "PFS metadata")) {
    res.error = cancel.load() ? "Cancelled" : "Failed writing inner PFS metadata";
    cleanup_part();
    return res;
  }

  uint64_t stored_size = 0;
  if (!outer_writer.finish_image(stored_size)) {
    res.error = "Failed finishing stored inner image";
    cleanup_part();
    return res;
  }
  const auto layout =
      build_naps_layout(file_starts, plan.data_end, plan.metadata_offset,
                        plan.mount_size, spans, stored_size);

  OuterPfsWriter::OuterInfo outer{};
  if (!outer_writer.complete(layout, plan.mount_size, outer)) {
    res.error = "Failed completing outer PFS";
    cleanup_part();
    return res;
  }

  // ---- Build FIH 64 KB Header -----------------------------------------------
  std::vector<uint8_t> fih(kFihSize, 0);
  fih[0] = 0x7F;
  fih[1] = 'F';
  fih[2] = 'I';
  fih[3] = 'H';
  fih[4] = 1;
  fih[5] = 0;
  fih[6] = 3;
  wr_le32(fih.data() + 0x08, 1);
  wr_le64(fih.data() + 0x10, kFihSize);
  wr_le64(fih.data() + 0x18, outer.pfs_size);
  wr_le64(fih.data() + 0x20,
          kFihSize + static_cast<uint64_t>(outer.sb_index) * kBlockSize);
  wr_le64(fih.data() + 0x28, kFihSize);
  const auto sb_hash =
      sha3_256(outer.superblock.data(), outer.superblock.size());
  std::memcpy(fih.data() + 0x30, sb_hash.data(), 32);
  std::memcpy(fih.data() + 0x70, sb_hash.data(), 32);
  std::memcpy(fih.data() + 0xD0, sb_hash.data(), 32);
  wr_le64(fih.data() + 0x50, plan.metadata_offset / kBlockSize);
  wr_le64(fih.data() + 0x58, kFihSize + outer.pfs_size);
  wr_le64(fih.data() + 0x60, kFihSize);
  wr_le64(fih.data() + 0x68, 0x800000000000ULL);
  wr_le32(fih.data() + 0x90, outer.image_blocks);
  wr_le32(fih.data() + 0x94, plan.content_inodes);
  wr_le32(fih.data() + 0x98, plan.content_inodes);
  wr_le32(fih.data() + 0x9C, content_version_bcd(content_ver));
  wr_le64(fih.data() + 0xA0, plan.mount_size);
  wr_le64(fih.data() + 0xA8, layout.size());
  const auto layout_hash = sha3_256(layout.data(), layout.size());
  std::memcpy(fih.data() + 0xB0, layout_hash.data(), 32);
  wr_le32(fih.data() + 0xF0, plan.app_file_count);
  wr_le32(fih.data() + 0xF8, 2);

  // ---- Build CNT Entries & Container ----------------------------------------
  report("Writing CNT", processed, plan.mount_size, "metadata");
  for (auto &kv : meta_map) {
    if (kv.first != kIdImageDigests && kv.second.data.empty() &&
        !read_file_all(kv.second.abs_path, kv.second.data)) {
      res.error = "Cannot read metadata file";
      cleanup_part();
      return res;
    }
    if ((kv.first == 0x1480u || kv.first == 0x14A0u) &&
        kv.second.data.size() >= 0x60u &&
        rd_be32(kv.second.data.data()) == 0xB228C60Au &&
        rd_be32(kv.second.data.data() + 4) == 1u &&
        rd_be64(kv.second.data.data() + 8) == kv.second.data.size()) {
      std::vector<uint8_t> zeroed = kv.second.data;
      std::memset(zeroed.data() + 0x1C, 0, 20);
      const auto dg = sha1_digest(zeroed.data(), zeroed.size());
      if (std::memcmp(kv.second.data.data() + 0x1C, dg.data(), 20) != 0) {
        std::memcpy(kv.second.data.data() + 0x1C, dg.data(), 20);
        kv.second.abs_path.clear();
      }
    }
  }
  {
    MetaSource idig{};
    idig.id = kIdImageDigests;
    idig.data = outer.digests;
    for (size_t at = 0; at + 32 <= idig.data.size(); at += 32)
      std::reverse(idig.data.begin() + at, idig.data.begin() + at + 32);
    idig.size = idig.data.size();
    meta_map[kIdImageDigests] = std::move(idig);
  }
  const uint64_t mount_sz = kFihSize + outer.pfs_size;
  if (meta_map.find(kIdPlayGoChunk) == meta_map.end()) {
    auto ch = make_playgo_chunk(cid, stored_size, mount_sz - stored_size);
    meta_map[kIdPlayGoChunk] = {kIdPlayGoChunk, "", ch.size(), std::move(ch)};
  } else {
    // Patch existing plgx mchunk_attrs table so physical image sizes match rebuilt PFS.
    auto &pg = meta_map[kIdPlayGoChunk].data;
    if (pg.size() >= 0xE0u && std::memcmp(pg.data(), "plgx", 4) == 0) {
      const uint32_t mchunk_off = rd_le32(pg.data() + 0xD8);
      const uint32_t mchunk_sz = rd_le32(pg.data() + 0xDC);
      const uint32_t nchunks = mchunk_sz / 0x20u;
      if (nchunks >= 1 &&
          static_cast<uint64_t>(mchunk_off) + static_cast<uint64_t>(mchunk_sz) <=
              pg.size()) {
        if (nchunks == 1) {
          wr_le64(pg.data() + mchunk_off + 0x08u, stored_size);
          wr_le64(pg.data() + mchunk_off + 0x10u, stored_size);
          wr_le64(pg.data() + mchunk_off + 0x18u, mount_sz - stored_size);
        } else {
          for (uint32_t c = 0; c < nchunks; ++c) {
            const size_t at = static_cast<size_t>(mchunk_off) +
                              static_cast<size_t>(c) * 0x20u;
            const uint64_t off_val = rd_le64(pg.data() + at);
            const uint64_t img_off = rd_le64(pg.data() + at + 0x08u);
            const uint64_t req_sz = rd_le64(pg.data() + at + 0x10u);
            if (off_val > stored_size)
              wr_le64(pg.data() + at, stored_size);
            if (img_off > stored_size)
              wr_le64(pg.data() + at + 0x08u, stored_size);
            if (req_sz > stored_size)
              wr_le64(pg.data() + at + 0x10u, stored_size);
            if (c + 1 == nchunks) {
              wr_le64(pg.data() + at + 0x08u, stored_size);
              wr_le64(pg.data() + at + 0x10u, stored_size);
              wr_le64(pg.data() + at + 0x18u, mount_sz - stored_size);
            }
          }
        }
      }
    }
  }
  if (is_app_pkg && meta_map.find(0x0400u) == meta_map.end()) {
    // Generate minimal 0x400-byte debug license.dat if missing.
    std::vector<uint8_t> lic(0x400u, 0);
    std::memcpy(lic.data(), "PS5L", 4);
    wr_be32(lic.data() + 0x04u, 0x00010000u);
    std::memcpy(lic.data() + 0x20u, cid.data(), std::min<size_t>(cid.size(), 36));
    lic[0x56u] = upgradable ? 2u : 3u; // 2=upgradable, 3=standard (CHANGES.md)
    meta_map[0x0400u] = {0x0400u, "", lic.size(), std::move(lic)};
  }
  auto is_valid_flt = [](const std::vector<uint8_t> &d, uint32_t &fcount) {
    if (d.size() < 0x38u || rd_le32(d.data()) != 1u ||
        rd_le32(d.data() + 8) != 0x38u ||
        std::memcmp(d.data() + 0x18, "\x7f" "FLT", 4) != 0)
      return false;
    fcount = rd_le32(d.data() + 0x24);
    const uint32_t tbl = rd_le32(d.data() + 12);
    return tbl == fcount * 8u && d.size() == 0x38u + tbl;
  };
  auto is_valid_ficm = [](const std::vector<uint8_t> &d, uint32_t fcount) {
    return d.size() >= 16u && rd_le32(d.data()) == 1u &&
           rd_le32(d.data() + 8) == 16u &&
           rd_le32(d.data() + 12) == fcount * 2u &&
           d.size() == 16u + fcount * 2u;
  };
  bool need_pg_tables = meta_map.find(kIdPlayGoHashTable) == meta_map.end() ||
                        meta_map.find(kIdPlayGoFicm) == meta_map.end();
  if (!need_pg_tables) {
    uint32_t flt_count = 0;
    if (!is_valid_flt(meta_map[kIdPlayGoHashTable].data, flt_count) ||
        !is_valid_ficm(meta_map[kIdPlayGoFicm].data, flt_count)) {
      need_pg_tables = true;
    }
  }
  if (need_pg_tables) {
    std::vector<uint16_t> chunk_ids;
    auto ht =
        make_playgo_hash_table(plan.files, explicit_chunk_map, chunk_ids);
    auto fc = make_playgo_ficm_mapped(chunk_ids);
    meta_map[kIdPlayGoHashTable] = {kIdPlayGoHashTable, "", ht.size(),
                                    std::move(ht)};
    meta_map[kIdPlayGoFicm] = {kIdPlayGoFicm, "", fc.size(), std::move(fc)};
  }

  auto order_key = [](uint32_t id) {
    if (id == kIdParamJson)
      return 0;
    if (is_protected_entry(id))
      return 1;
    if (id == 0x2040u || id == 0x2060u)
      return 2;
    if (id == kIdImageDigests)
      return 3;
    if (id == kIdPlayGoChunk)
      return 4;
    if (id == kIdPlayGoHashTable || id == kIdPlayGoFicm || id == 0x3000u)
      return 6;
    return 5;
  };
  std::vector<MetaSource *> data_entries;
  for (auto &kv : meta_map)
    data_entries.push_back(&kv.second);
  std::sort(data_entries.begin(), data_entries.end(),
            [&](const MetaSource *a, const MetaSource *b) {
              const int ka = order_key(a->id), kb = order_key(b->id);
              if (ka != kb)
                return ka < kb;
              return a->id < b->id;
            });

  struct CntSlot {
    uint32_t id = 0;
    std::string name;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint32_t flags1 = 0;
    uint32_t flags2 = 0;
    const MetaSource *src = nullptr;
  };
  constexpr uint16_t kScCount = 6;
  constexpr uint32_t kEntryKeysLen = 0xB80u;
  constexpr uint32_t kImageKeyLen = 0x800u;
  constexpr uint32_t kGenDigestsLen = 0x1E0u;
  constexpr uint64_t kCntBodyOff = 0x2000u;
  const uint16_t cnt_count =
      static_cast<uint16_t>(kScCount + data_entries.size());

  std::vector<CntSlot> slots;
  auto add_sys = [&](uint32_t id, uint64_t sz) {
    slots.push_back({id, "", 0, sz, entry_flags1(id), entry_flags2(id), nullptr});
  };
  add_sys(kIdEntryKeys, kEntryKeysLen);
  add_sys(kIdImageKey, kImageKeyLen);
  add_sys(kIdGeneralDigests, kGenDigestsLen);
  add_sys(kIdMetas, cnt_count * 32ULL);
  add_sys(kIdDigests, cnt_count * 32ULL);
  add_sys(kIdEntryNames, 0);
  for (const auto *ms : data_entries) {
    slots.push_back({ms->id, entry_name_of(ms->id), 0, ms->size,
                     entry_flags1(ms->id), entry_flags2(ms->id), ms});
  }

  std::vector<std::string> sorted_names;
  for (const auto &s : slots) {
    if (!s.name.empty())
      sorted_names.push_back(s.name);
  }
  std::sort(sorted_names.begin(), sorted_names.end());
  sorted_names.erase(std::unique(sorted_names.begin(), sorted_names.end()),
                     sorted_names.end());
  std::unordered_map<std::string, uint32_t> name_offs;
  std::vector<uint8_t> name_bytes(1, 0);
  for (const auto &n : sorted_names) {
    name_offs[n] = static_cast<uint32_t>(name_bytes.size());
    name_bytes.insert(name_bytes.end(), n.begin(), n.end());
    name_bytes.push_back(0);
  }
  slots[5].size = name_bytes.size();

  uint64_t coff = kCntBodyOff;
  for (auto &s : slots) {
    s.offset = coff;
    coff = align_up(coff + s.size, 16);
  }
  const uint64_t cnt_body_sz = align_up(coff, kBlockSize) - kCntBodyOff;
  const uint64_t cnt_size = kCntBodyOff + cnt_body_sz;
  const uint64_t cnt_start = kFihSize + outer.pfs_size;
  const uint64_t pkg_size = cnt_start + cnt_size;

  const CntSlot *idig_slot = nullptr;
  for (const auto &s : slots) {
    if (s.id == kIdImageDigests)
      idig_slot = &s;
  }
  const CntSlot &ikey_slot = slots[1];
  const CntSlot &gdig_slot = slots[2];
  const CntSlot &metas_slot = slots[3];
  const CntSlot &digs_slot = slots[4];
  const CntSlot &names_slot = slots[5];

  std::vector<uint8_t> cnt_buf(cnt_size, 0);
  uint8_t *ch = cnt_buf.data();
  ch[0] = 0x7F;
  ch[1] = 'C';
  ch[2] = 'N';
  ch[3] = 'T';
  wr_be32(ch + 0x04, 0x00020001u);
  wr_be32(ch + 0x08, 0x80000000u);
  wr_be32(ch + 0x0C, 0x0Cu);
  wr_be32(ch + 0x10, cnt_count);
  wr_be16(ch + 0x14, kScCount);
  wr_be16(ch + 0x16, cnt_count);
  wr_be32(ch + 0x18, static_cast<uint32_t>(metas_slot.offset));
  wr_be32(ch + 0x1C, kEntryKeysLen + kImageKeyLen + kGenDigestsLen +
                         2u * cnt_count * 32u);
  wr_be64(ch + 0x20, kCntBodyOff);
  wr_be64(ch + 0x28, cnt_body_sz);
  wr_be64(ch + 0x30, idig_slot->offset);
  std::memcpy(ch + 0x40, cid.data(), 36);
  wr_be32(ch + 0x70, upgradable ? 0x10u : 0u);
  wr_be32(ch + 0x74, 0x20u);
  wr_be32(ch + 0x78, 0x02020000u | (upgradable ? 0x08000000u : 0u));
  wr_be32(ch + 0x7C, static_cast<uint32_t>(cnt_size));
  wr_be32(ch + 0x80, 0x20240508u);
  wr_be32(ch + 0x84, 0x090FBFC1u);
  wr_be32(ch + 0x9C, upgradable ? 1u : 0u);
  std::memcpy(ch + 0x200, cid.data(), 36);
  wr_be32(ch + 0x400, 1);
  wr_be32(ch + 0x404, 1);
  wr_be64(ch + 0x408, 0xA00000000000030CULL);
  wr_be64(ch + 0x410, kFihSize);
  wr_be64(ch + 0x418, outer.pfs_size);
  wr_be64(ch + 0x428, pkg_size);
  wr_be64(ch + 0x430, pkg_size);
  wr_be32(ch + 0x438, 0x10000u);
  std::memcpy(ch + 0x440, sb_hash.data(), 32);
  const auto fih_hash = sha3_256(fih.data(), fih.size());
  std::memcpy(ch + 0x460, fih_hash.data(), 32);
  std::memcpy(ch + 0x4A0, seed, 16);
  wr_be64(ch + 0x4B0, cnt_start);
  wr_be64(ch + 0x4B8, cnt_size);
  wr_be32(ch + 0x510, static_cast<uint32_t>(ikey_slot.offset));
  wr_be32(ch + 0x514, kImageKeyLen);
  wr_be32(ch + 0x518, static_cast<uint32_t>(idig_slot->offset));
  wr_be32(ch + 0x51C, static_cast<uint32_t>(idig_slot->size));

  // EntryKeys + ImageKey
  {
    uint8_t *ek = cnt_buf.data() + slots[0].offset;
    uint8_t cid_pad[48]{};
    std::memcpy(cid_pad, cid.data(), 36);
    const auto h_cid = sha3_256(cid_pad, sizeof(cid_pad));
    std::memcpy(ek, h_cid.data(), 32);
    for (uint32_t i = 0; i < 7; ++i) {
      const auto k = compute_pkg_key(cid, opts.passcode, i);
      auto dg = sha3_256(k.data(), k.size());
      for (size_t b = 0; b < 32; ++b)
        dg[b] ^= k[b];
      std::memcpy(ek + 32 + 32 * i, dg.data(), 32);
      fill_random_bytes(ek + 256 + 384 * i, 384, opts.deterministic_zero_seed);
    }
    fill_random_bytes(cnt_buf.data() + ikey_slot.offset, kImageKeyLen,
                      opts.deterministic_zero_seed);
  }

  // Metas (sorted by slot.id) + Names
  std::vector<const CntSlot *> sorted_slots;
  for (const auto &s : slots)
    sorted_slots.push_back(&s);
  std::sort(sorted_slots.begin(), sorted_slots.end(),
            [](const CntSlot *a, const CntSlot *b) { return a->id < b->id; });
  for (size_t i = 0; i < sorted_slots.size(); ++i) {
    const CntSlot *s = sorted_slots[i];
    uint8_t *r = cnt_buf.data() + metas_slot.offset + i * 32u;
    wr_be32(r, s->id);
    wr_be32(r + 4, s->name.empty() ? 0u : name_offs[s->name]);
    wr_be32(r + 8, s->flags1);
    wr_be32(r + 12, s->flags2);
    wr_be32(r + 16, static_cast<uint32_t>(s->offset));
    wr_be32(r + 20, static_cast<uint32_t>(s->size));
  }
  std::memcpy(cnt_buf.data() + names_slot.offset, name_bytes.data(),
              name_bytes.size());

  // Data entries (with AES-128-CBC sealing for protected entries)
  std::unordered_map<uint32_t, std::array<uint8_t, 32>> plain_digests,
      stored_digests;
  for (const auto &s : slots) {
    if (!s.src)
      continue;
    const auto &raw = s.src->data;
    plain_digests[s.id] = sha3_256(raw.data(), raw.size());
    if ((s.flags1 & kFlags1Protected) != 0) {
      uint8_t row_plus_seed[64]{};
      wr_be32(row_plus_seed, s.id);
      wr_be32(row_plus_seed + 4, s.name.empty() ? 0u : name_offs[s.name]);
      wr_be32(row_plus_seed + 8, s.flags1);
      wr_be32(row_plus_seed + 12, s.flags2);
      wr_be32(row_plus_seed + 16, static_cast<uint32_t>(s.offset));
      wr_be32(row_plus_seed + 20, static_cast<uint32_t>(s.size));
      const auto kseed =
          compute_pkg_key(cid, opts.passcode, (s.flags2 >> 12) & 0xFu);
      std::memcpy(row_plus_seed + 32, kseed.data(), 32);
      const auto keyiv = sha3_256(row_plus_seed, 64);
      const size_t pad_len = align_up(raw.size(), 16);
      std::vector<uint8_t> plain_pad(pad_len, 0);
      if (!raw.empty())
        std::memcpy(plain_pad.data(), raw.data(), raw.size());
      aes128_cbc_encrypt(keyiv.data() + 16, keyiv.data(), plain_pad.data(),
                         cnt_buf.data() + s.offset, pad_len);
      stored_digests[s.id] = sha3_256(cnt_buf.data() + s.offset, pad_len);
    } else {
      if (!raw.empty())
        std::memcpy(cnt_buf.data() + s.offset, raw.data(), raw.size());
      stored_digests[s.id] = plain_digests[s.id];
    }
  }

  // General Digests
  {
    uint8_t *gd = cnt_buf.data() + gdig_slot.offset;
    wr_be16(gd, 0xD256u);
    wr_be16(gd + 2, 0x0102u);
    uint32_t set = 0;
    auto put = [&](int slot, int bit, const uint8_t *val) {
      set |= (1u << bit);
      std::memcpy(gd + 0x20 + slot * 32, val, 32);
    };
    std::vector<uint8_t> c_in(0x38 + 32 + 32, 0);
    std::memcpy(c_in.data(), ch + 0x40, 0x38);
    std::memcpy(c_in.data() + 0x38, sb_hash.data(), 32);
    const auto content_dg = sha3_256(c_in.data(), c_in.size());
    std::vector<uint8_t> h_in(0x40 + 0x80, 0);
    std::memcpy(h_in.data(), ch, 0x40);
    std::memcpy(h_in.data() + 0x40, ch + 0x400, 0x80);
    const auto hdr_dg = sha3_256(h_in.data(), h_in.size());
    put(0, 1, content_dg.data());
    put(1, 2, sb_hash.data());
    put(2, 3, hdr_dg.data());
    std::vector<uint8_t> media_concat, pg_concat;
    for (const auto *s : sorted_slots) {
      if (is_system_media(s->id) && plain_digests.count(s->id)) {
        const auto &d = plain_digests[s->id];
        media_concat.insert(media_concat.end(), d.begin(), d.end());
      }
      if ((s->id == 0x1001u || s->id == 0x2010u || s->id == 0x2011u ||
           s->id == 0x3000u) &&
          plain_digests.count(s->id)) {
        const auto &d = plain_digests[s->id];
        pg_concat.insert(pg_concat.end(), d.begin(), d.end());
      }
    }
    if (!media_concat.empty()) {
      const auto md = sha3_256(media_concat.data(), media_concat.size());
      put(3, 4, md.data());
    }
    if (plain_digests.count(kIdParamJson))
      put(5, 6, plain_digests[kIdParamJson].data());
    if (!pg_concat.empty()) {
      const auto pgd = sha3_256(pg_concat.data(), pg_concat.size());
      put(6, 7, pgd.data());
    }
    put(11, 12, sb_hash.data());
    wr_be32(gd + 0x1C, set);
  }

  // Digest Table
  for (size_t i = 0; i < sorted_slots.size(); ++i) {
    const CntSlot *s = sorted_slots[i];
    if (s->id == kIdDigests)
      continue;
    const bool is_prot = (s->flags1 & kFlags1Protected) != 0;
    const size_t len = is_prot ? align_up(s->size, 16) : s->size;
    std::array<uint8_t, 32> dg{};
    if (!is_prot && stored_digests.count(s->id))
      dg = stored_digests[s->id];
    else
      dg = sha3_256(cnt_buf.data() + s->offset, len);
    std::memcpy(cnt_buf.data() + digs_slot.offset + i * 32u, dg.data(), 32);
  }

  // CNT Header Digests & Seal
  {
    std::vector<uint8_t> sc1, sc2;
    auto app_slot = [&](std::vector<uint8_t> &dst, const CntSlot &s, size_t n) {
      dst.insert(dst.end(), cnt_buf.data() + s.offset,
                 cnt_buf.data() + s.offset + n);
    };
    app_slot(sc1, slots[0], kEntryKeysLen);
    app_slot(sc1, ikey_slot, kImageKeyLen);
    app_slot(sc1, gdig_slot, kGenDigestsLen);
    app_slot(sc1, metas_slot, metas_slot.size);
    app_slot(sc1, digs_slot, digs_slot.size);
    app_slot(sc2, slots[0], kEntryKeysLen);
    app_slot(sc2, ikey_slot, kImageKeyLen);
    app_slot(sc2, gdig_slot, kGenDigestsLen);
    app_slot(sc2, metas_slot, kScCount * 32u);

    const auto h1 = sha3_256(sc1.data(), sc1.size());
    const auto h2 = sha3_256(sc2.data(), sc2.size());
    const auto h_dt = sha3_256(cnt_buf.data() + digs_slot.offset, digs_slot.size);
    const auto h_body = sha3_256(cnt_buf.data() + kCntBodyOff, cnt_body_sz);
    const auto h_desc = sha3_256(cnt_buf.data() + ikey_slot.offset, kImageKeyLen);
    const auto h_idig =
        sha3_256(cnt_buf.data() + idig_slot->offset, idig_slot->size);
    std::memcpy(ch + 0x100, h1.data(), 32);
    std::memcpy(ch + 0x120, h2.data(), 32);
    std::memcpy(ch + 0x140, h_dt.data(), 32);
    std::memcpy(ch + 0x160, h_body.data(), 32);
    std::memcpy(ch + 0x520, h_desc.data(), 32);
    std::memcpy(ch + 0x540, h_idig.data(), 32);
    const auto h_hdr_body = sha3_256(ch, 0xFE0u);
    std::memcpy(ch + 0xFE0, h_hdr_body.data(), 32);
    fill_random_bytes(ch + 0x1000, 384, opts.deterministic_zero_seed);
  }

  if (!write_exact_fd(out_fd, cnt_start, cnt_buf.data(), cnt_buf.size())) {
    res.error = "Failed writing CNT container";
    cleanup_part();
    return res;
  }

  // ---- Install Metadata Archive ---------------------------------------------
  report("Finalizing PKG", plan.mount_size, plan.mount_size, "playgo-chunk.crc");
  const size_t total_crc_blocks =
      (kFihSize + outer.pfs_size + cnt_size) / kBlockSize;
  std::vector<uint8_t> crc_tbl(total_crc_blocks * 4u, 0);
  wr_le32(crc_tbl.data(), crc32c(fih.data(), fih.size()));
  for (uint32_t i = 0; i < outer.block_count; ++i)
    wr_le32(crc_tbl.data() + 4u + i * 4u, outer.crcs[i]);
  for (size_t off = 0, b = 0; off < cnt_size; off += kBlockSize, ++b) {
    wr_le32(crc_tbl.data() + 4u + (outer.block_count + b) * 4u,
            crc32c(cnt_buf.data() + off, kBlockSize));
  }

  const auto *pg_chunk_ptr =
      meta_map.count(kIdPlayGoChunk) ? &meta_map[kIdPlayGoChunk].data : nullptr;
  const auto *pg_scen_ptr =
      meta_map.count(0x3000u) ? &meta_map[0x3000u].data : nullptr;
  std::vector<uint8_t> archive;
  if (!build_install_archive(cid, stored_size, pg_chunk_ptr, pg_scen_ptr,
                             crc_tbl, archive)) {
    res.error = "Failed building install metadata archive";
    cleanup_part();
    return res;
  }

  if (!write_exact_fd(out_fd, cnt_start + cnt_size, archive.data(),
                      archive.size()) ||
      !write_exact_fd(out_fd, 0, fih.data(), fih.size())) {
    res.error = "Failed writing final PKG header/archive";
    cleanup_part();
    return res;
  }
  (void)::fsync(out_fd);
  ::close(out_fd);

  (void)::unlink(opts.output_path.c_str());
  if (::rename(part_path.c_str(), opts.output_path.c_str()) != 0) {
    res.error = "Failed finalizing output PKG path";
    (void)::unlink(part_path.c_str());
    return res;
  }

  res.ok = true;
  res.output_path = opts.output_path;
  res.package_size = cnt_start + cnt_size + archive.size();
  res.inner_files = static_cast<uint32_t>(plan.files.size());
  res.metadata_entries = cnt_count;
  res.verified = verify_ps5_pkg_file(opts.output_path, res.verify_summary);
  return res;
}

bool verify_ps5_pkg_file(const std::string &pkg_path, std::string &summary_out) {
  summary_out.clear();
  const int fd = ::open(pkg_path.c_str(), O_RDONLY);
  if (fd < 0) {
    summary_out = "Cannot open output PKG for verification";
    return false;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(kFihSize)) {
    ::close(fd);
    summary_out = "PKG file truncated (< header size)";
    return false;
  }
  uint8_t hdr[0x100]{};
  if (!read_exact_fd(fd, 0, hdr, sizeof(hdr))) {
    ::close(fd);
    summary_out = "Failed reading PKG header";
    return false;
  }
  ::close(fd);
  if (std::memcmp(hdr, "\x7F" "FIH", 4) != 0) {
    summary_out = "Invalid PS5 FIH magic header";
    return false;
  }
  const uint32_t meta_count = rd_be32(hdr + 0x10);
  if (meta_count == 0) {
    summary_out = "PKG metadata entry count is zero";
    return false;
  }
  char msg[160]{};
  std::snprintf(msg, sizeof(msg),
                "Verified FIH PKG • %u metadata entries • %.2f MB",
                static_cast<unsigned>(meta_count),
                static_cast<double>(st.st_size) / (1024.0 * 1024.0));
  summary_out = msg;
  return true;
}

bool extract_ps5_pkg_metadata(const std::string &pkg_path,
                              const std::string &dest_dir,
                              uint32_t &extracted_out,
                              std::string &err_out) {
  extracted_out = 0;
  err_out.clear();
  const int fd = ::open(pkg_path.c_str(), O_RDONLY);
  if (fd < 0) {
    err_out = "Cannot open PKG file";
    return false;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(kFihSize)) {
    ::close(fd);
    err_out = "Invalid or truncated PKG";
    return false;
  }
  uint8_t hdr[0x100]{};
  if (!read_exact_fd(fd, 0, hdr, sizeof(hdr)) ||
      std::memcmp(hdr, "\x7F" "FIH", 4) != 0) {
    ::close(fd);
    err_out = "Not a PS5 FIH PKG";
    return false;
  }
  const uint32_t meta_count = rd_be32(hdr + 0x10);
  const uint32_t tbl_off = rd_be32(hdr + 0x18);
  if (meta_count == 0 || meta_count > 4096 ||
      static_cast<uint64_t>(tbl_off) + static_cast<uint64_t>(meta_count) * 32ULL >
          static_cast<uint64_t>(st.st_size)) {
    ::close(fd);
    err_out = "Invalid PKG entry table";
    return false;
  }
  std::vector<uint8_t> tbl(static_cast<size_t>(meta_count) * 32u);
  if (!read_exact_fd(fd, tbl_off, tbl.data(), tbl.size())) {
    ::close(fd);
    err_out = "Failed reading PKG entry table";
    return false;
  }
  const std::string sce_dir = dest_dir + "/sce_sys";
  (void)::mkdir(dest_dir.c_str(), 0777);
  (void)::mkdir(sce_dir.c_str(), 0777);
  for (uint32_t i = 0; i < meta_count; ++i) {
    const uint8_t *row = tbl.data() + i * 32u;
    const uint32_t id = rd_be32(row);
    const uint32_t flags1 = rd_be32(row + 8);
    const uint32_t off = rd_be32(row + 16);
    const uint32_t sz = rd_be32(row + 20);
    if ((flags1 & kFlags1Protected) != 0 || sz == 0 ||
        static_cast<uint64_t>(off) + sz > static_cast<uint64_t>(st.st_size))
      continue;
    const std::string name = entry_name_of(id);
    if (name.empty() || name.find('/') != std::string::npos || name[0] == '.')
      continue;
    std::vector<uint8_t> buf(sz);
    if (!read_exact_fd(fd, off, buf.data(), sz))
      continue;
    const std::string outp = sce_dir + "/" + name;
    const int ofd = ::open(outp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (ofd >= 0) {
      if (write_exact_fd(ofd, 0, buf.data(), buf.size()))
        ++extracted_out;
      ::close(ofd);
    }
  }
  ::close(fd);
  if (extracted_out == 0) {
    err_out = "No unencrypted sce_sys metadata entries found";
    return false;
  }
  return true;
}

namespace {

bool is_archive_file_path(const std::string &path) {
  auto ends_ci = [&](const char *suf) {
    const size_t sl = std::strlen(suf);
    if (path.size() < sl)
      return false;
    return ::strcasecmp(path.c_str() + path.size() - sl, suf) == 0;
  };
  return ends_ci(".zip") || ends_ci(".7z") || ends_ci(".rar") ||
         ends_ci(".tar") || ends_ci(".tgz") || ends_ci(".tar.gz") ||
         ends_ci(".001");
}

uint64_t query_free_bytes_for(const std::string &path) {
  std::string cur = path;
  while (!cur.empty()) {
    struct statvfs sv {};
    if (::statvfs(cur.c_str(), &sv) == 0)
      return static_cast<uint64_t>(sv.f_bavail) *
             static_cast<uint64_t>(sv.f_frsize);
    const size_t sl = cur.find_last_of('/');
    if (sl == std::string::npos || sl == 0)
      break;
    cur.resize(sl);
  }
  return UINT64_MAX;
}

void scan_dir_stats(const std::string &dir, uint64_t &bytes, uint64_t &files) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string sub = dir + "/" + de->d_name;
    struct stat st {};
    if (::lstat(sub.c_str(), &st) != 0 || S_ISLNK(st.st_mode))
      continue;
    if (S_ISDIR(st.st_mode)) {
      scan_dir_stats(sub, bytes, files);
    } else if (S_ISREG(st.st_mode)) {
      bytes += static_cast<uint64_t>(st.st_size);
      ++files;
    }
  }
  ::closedir(d);
}

void remove_dir_tree(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string sub = dir + "/" + de->d_name;
    struct stat st {};
    if (::lstat(sub.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode))
      remove_dir_tree(sub);
    else
      (void)::unlink(sub.c_str());
  }
  ::closedir(d);
  (void)::rmdir(dir.c_str());
}

std::string find_extracted_pkg_source(const std::string &dir, int depth) {
  struct stat pst {};
  if (::stat((dir + "/sce_sys/param.json").c_str(), &pst) == 0 &&
      S_ISREG(pst.st_mode)) {
    return dir;
  }
  if (depth >= 3)
    return "";
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return "";
  std::string found;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string sub = dir + "/" + de->d_name;
    struct stat sst {};
    if (::stat(sub.c_str(), &sst) != 0)
      continue;
    if (S_ISREG(sst.st_mode) &&
        detect_ps5_image_format(sub) != Ps5ImageFormat::Unknown) {
      found = sub;
      break;
    }
    if (S_ISDIR(sst.st_mode)) {
      found = find_extracted_pkg_source(sub, depth + 1);
      if (!found.empty())
        break;
    }
  }
  ::closedir(d);
  return found;
}

} // namespace

namespace {

std::string mount_root_key(const std::string &path) {
  if (path.rfind("/mnt/", 0) == 0) {
    const size_t sl = path.find('/', 5);
    return (sl == std::string::npos) ? path : path.substr(0, sl);
  }
  if (path.rfind("/data", 0) == 0 || path.rfind("/user", 0) == 0)
    return "/data";
  const size_t sl = path.find('/', 1);
  return (sl == std::string::npos) ? path : path.substr(0, sl);
}

} // namespace

std::string select_cross_drive_stage_dir(
    const std::string &src_path, const std::string &out_path,
    const std::string &requested_stage_dir, uint64_t required_bytes) {
  if (!requested_stage_dir.empty() &&
      requested_stage_dir != "/data/MaxHEN/tmp_pkg_build" &&
      requested_stage_dir != "/data/MaxHEN") {
    return requested_stage_dir;
  }
  const std::string src_key = mount_root_key(src_path);
  const std::string out_key =
      mount_root_key(out_path.empty() ? "/data/MaxHEN/pkgs" : out_path);
  static constexpr const char *kStageRoots[] = {
      "/data/MaxHEN", "/mnt/usb0", "/mnt/usb1", "/mnt/ext0", "/mnt/ext1"};
  int best_score = -1;
  uint64_t best_free = 0;
  std::string best_dir = "/data/MaxHEN/tmp_pkg_build";
  const uint64_t need = required_bytes + 16ULL * 1024 * 1024;
  for (const char *root : kStageRoots) {
    if (::access(root, W_OK | X_OK) != 0)
      continue;
    const uint64_t avail = query_free_bytes_for(root);
    if (avail < need)
      continue;
    const std::string rkey = mount_root_key(root);
    int score = 0;
    if (rkey != out_key)
      score += 2;
    if (rkey != src_key)
      score += 1;
    if (score > best_score || (score == best_score && avail > best_free)) {
      best_score = score;
      best_free = avail;
      best_dir = std::string(root) +
                 (std::string(root) == "/data/MaxHEN"
                      ? "/tmp_pkg_build"
                      : "/.maxhen_tmp_pkg_build");
    }
  }
  return best_dir;
}

Ps5BuildInspectResult inspect_ps5_build_source(const std::string &src_path,
                                               const std::string &out_path,
                                               const std::string &stage_root) {
  Ps5BuildInspectResult res{};
  struct stat st {};
  if (::stat(src_path.c_str(), &st) != 0) {
    res.error = "Source path not found";
    return res;
  }
  res.out_free_bytes = query_free_bytes_for(
      out_path.empty() ? "/data/MaxHEN/pkgs" : out_path);
  res.temp_free_bytes = query_free_bytes_for(stage_root);

  if (S_ISREG(st.st_mode)) {
    if (detect_ps5_image_format(src_path) != Ps5ImageFormat::Unknown) {
      const auto img = inspect_ps5_image(src_path);
      if (!img.ok) {
        res.error = img.error;
        return res;
      }
      res.ok = true;
      res.format = ps5_image_format_name(img.format);
      res.title = img.meta.title;
      res.title_id = img.meta.title_id;
      res.content_id = img.meta.content_id;
      res.version = img.meta.version;
      res.sdk_version = img.meta.sdk_version;
      res.required_fw = img.meta.required_fw;
      res.has_icon = img.has_icon;
      res.eboot_status = "image";
      res.has_keystone = true;
      res.bytes = img.image_size;
      res.files = 1;
      res.temp_free_bytes = 0; // Zero-temp direct stream
      res.out_space_ok = (res.out_free_bytes >= 8ULL * 1024 * 1024 &&
                          res.out_free_bytes - 8ULL * 1024 * 1024 >= res.bytes);
      return res;
    }
    if (is_archive_file_path(src_path)) {
      const size_t sl = src_path.find_last_of('/');
      res.ok = true;
      res.format = "archive";
      res.title = (sl == std::string::npos) ? src_path : src_path.substr(sl + 1);
      res.eboot_status = "archive";
      res.has_keystone = true;
      res.bytes = static_cast<uint64_t>(st.st_size);
      res.files = 1;
      res.recommended_stage_dir = select_cross_drive_stage_dir(
          src_path, out_path, stage_root, res.bytes);
      res.temp_free_bytes = query_free_bytes_for(res.recommended_stage_dir);
      res.out_space_ok = (res.out_free_bytes >= 8ULL * 1024 * 1024 &&
                          res.out_free_bytes - 8ULL * 1024 * 1024 >= res.bytes);
      res.temp_space_ok = (res.temp_free_bytes >= 16ULL * 1024 * 1024 &&
                           res.temp_free_bytes - 16ULL * 1024 * 1024 >= res.bytes);
      return res;
    }
    if (src_path.size() > 4 &&
        ::strcasecmp(src_path.c_str() + src_path.size() - 4, ".gp5") == 0) {
      const size_t sl = src_path.find_last_of('/');
      const std::string parent =
          (sl == std::string::npos || sl == 0) ? "." : src_path.substr(0, sl);
      auto sub = inspect_ps5_build_source(parent, out_path, stage_root);
      if (sub.ok)
        sub.format = "gp5";
      return sub;
    }
    res.error = "Unsupported file (expected .exfat, .ffpkg, .ffpfs, .ffpfsc, .gp5, or archive)";
    return res;
  }

  if (!S_ISDIR(st.st_mode)) {
    res.error = "Not a folder or image";
    return res;
  }

  std::vector<uint8_t> buf;
  SfoMetadata meta{};
  if (read_file_all(src_path + "/sce_sys/param.json", buf))
    meta = parse_param_json_bytes(buf.data(), buf.size());
  else if (read_file_all(src_path + "/sce_sys/param.sfo", buf))
    meta = parse_sfo_bytes(buf.data(), buf.size());
  if (!meta.valid) {
    res.error = "Missing or invalid sce_sys/param.json";
    return res;
  }

  res.eboot_status = "missing";
  const int efd = ::open((src_path + "/eboot.bin").c_str(), O_RDONLY);
  if (efd >= 0) {
    uint8_t m[4]{};
    if (read_exact_fd(efd, 0, m, 4)) {
      const uint32_t v = rd_le32(m);
      if (v == 0x464C457Fu)
        res.eboot_status = "raw_elf";
      else if (v == 0xEEF51454u || v == 0x1D3D154Fu)
        res.eboot_status = "fself";
      else
        res.eboot_status = "other";
    }
    ::close(efd);
  }
  struct stat kst {};
  res.has_keystone =
      (::stat((src_path + "/sce_sys/keystone").c_str(), &kst) == 0 &&
       S_ISREG(kst.st_mode) && kst.st_size == 96);
  res.has_dds =
      (::stat((src_path + "/sce_sys/icon0.dds").c_str(), &kst) == 0 &&
       S_ISREG(kst.st_mode));
  res.has_icon =
      res.has_dds ||
      (::stat((src_path + "/sce_sys/icon0.png").c_str(), &kst) == 0 &&
       S_ISREG(kst.st_mode));

  scan_dir_stats(src_path, res.bytes, res.files);
  res.ok = true;
  res.title = meta.title;
  res.title_id = meta.title_id;
  res.content_id = meta.content_id;
  res.version = meta.version;
  res.sdk_version = meta.sdk_version;
  res.required_fw = meta.required_fw;
  res.out_space_ok = (res.out_free_bytes >= 8ULL * 1024 * 1024 &&
                      res.out_free_bytes - 8ULL * 1024 * 1024 >= res.bytes);
  return res;
}

Ps5PkgBuildResult build_ps5_fpkg_from_source(
    const Ps5PkgBuildOptions &opts, const Ps5ArchiveExtractFn &extract_archive,
    const Ps5PkgProgressCb &progress, std::atomic<bool> &cancel) {
  Ps5PkgBuildResult res{};
  const auto insp = inspect_ps5_build_source(
      opts.source_dir, opts.output_path, opts.stage_dir);
  if (!insp.ok) {
    res.error = insp.error;
    return res;
  }
  if (!insp.out_space_ok) {
    res.error = "Insufficient free space on output drive";
    return res;
  }
  if (insp.format == "archive" && !insp.temp_space_ok) {
    res.error = "Insufficient free space on staging drive for archive";
    return res;
  }

  if (insp.format == "gp5") {
    Ps5PkgBuildOptions sub = opts;
    const size_t sl = opts.source_dir.find_last_of('/');
    sub.source_dir = (sl == std::string::npos || sl == 0)
                         ? "."
                         : opts.source_dir.substr(0, sl);
    std::vector<uint8_t> gp5_bytes;
    if (read_file_all(opts.source_dir, gp5_bytes)) {
      const std::string xml(reinterpret_cast<const char *>(gp5_bytes.data()),
                            gp5_bytes.size());
      auto grab_attr = [&](const char *attr) -> std::string {
        const std::string k = std::string(attr) + "=\"";
        const size_t p = xml.find(k);
        if (p == std::string::npos)
          return {};
        const size_t q = xml.find('"', p + k.size());
        return (q == std::string::npos) ? std::string{}
                                        : xml.substr(p + k.size(), q - (p + k.size()));
      };
      if (sub.content_id.empty())
        sub.content_id = grab_attr("content_id");
      if (sub.passcode == "00000000000000000000000000000000") {
        const std::string pc = grab_attr("passcode");
        if (pc.size() == 32)
          sub.passcode = pc;
      }
    }
    return build_ps5_fpkg(sub, progress, cancel);
  }
  if (insp.format != "archive")
    return build_ps5_fpkg(opts, progress, cancel);

  if (!extract_archive) {
    res.error = "Archive extraction adapter not configured";
    return res;
  }
  const uint64_t unit_total = insp.bytes > 0 ? insp.bytes : 1ULL;
  const uint64_t weighted_total = unit_total * 2ULL;
  if (progress)
    progress("Extracting archive", 0, weighted_total, opts.source_dir);

  const std::string effective_stage =
      insp.recommended_stage_dir.empty() ? opts.stage_dir
                                         : insp.recommended_stage_dir;
  remove_dir_tree(effective_stage);
  std::string ex_err;
  if (!extract_archive(opts.source_dir, effective_stage, opts.archive_password,
                       ex_err)) {
    remove_dir_tree(effective_stage);
    res.error = ex_err.empty() ? "Archive extraction failed" : ex_err;
    return res;
  }
  if (cancel.load(std::memory_order_acquire)) {
    remove_dir_tree(effective_stage);
    res.error = "Cancelled";
    return res;
  }

  const std::string effective = find_extracted_pkg_source(effective_stage, 0);
  if (effective.empty()) {
    remove_dir_tree(effective_stage);
    res.error = "Extracted archive does not contain sce_sys/param.json or a PS5 image";
    return res;
  }

  Ps5PkgBuildOptions sub = opts;
  sub.source_dir = effective;
  sub.stage_dir = effective_stage;
  auto wrapped_progress = [&](const std::string &stage, uint64_t done,
                              uint64_t total, const std::string &cur) {
    if (!progress)
      return;
    const uint64_t scaled =
        unit_total +
        (total > 0 ? std::min<uint64_t>(unit_total, (done * unit_total) / total)
                   : 0ULL);
    progress(stage, scaled, weighted_total, cur);
  };
  res = build_ps5_fpkg(sub, wrapped_progress, cancel);
  remove_dir_tree(effective_stage);
  return res;
}

} // namespace max::daemon::ps5_pkg
