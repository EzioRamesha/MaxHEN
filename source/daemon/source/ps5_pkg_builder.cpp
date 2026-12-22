/* Copyright (C) 2026 MaxHEN
 *
 * Streaming PS5 Debug / FPKG (\x7FFIH) package builder (ported from
 * itsmemac/Packwright Packwright.Pkg, GPL-3.0).
 */
#include "ps5_pkg_builder.hpp"

#include "max_cjson.hpp"
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"
#include "ps5_pkg_crypto.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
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
uint64_t rd_le64(const uint8_t *p) {
  return static_cast<uint64_t>(rd_le32(p)) |
         (static_cast<uint64_t>(rd_le32(p + 4)) << 32);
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
};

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
    const std::string rel =
        rel_prefix.empty() ? de->d_name : (rel_prefix + "/" + de->d_name);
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
      files.push_back({rel, abs, sz, is_module_file(abs, sz)});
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
  for (size_t i = 0; i < afid_order.size(); ++i) {
    afid_order[i]->afid = static_cast<uint32_t>(i);
    afid_order[i]->logical_offset = cursor;
    cursor += afid_order[i]->size;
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

  uint64_t data_blocks = (data_end + kBlockSize - 1) / kBlockSize;
  constexpr uint64_t kReserveBlocks = 61;
  while ((data_blocks + kReserveBlocks) % 4 != 0)
    ++data_blocks;
  const uint64_t sb_block = data_blocks + kReserveBlocks;
  const uint32_t inode_size = 0xA8u;
  const uint32_t inodes_per_block = kBlockSize / inode_size;
  const uint32_t inode_blocks =
      (inode_count + inodes_per_block - 1) / inodes_per_block;
  if (inode_blocks > 12) {
    err = "Folder has too many files (>4600) for single-block inner inode table";
    return false;
  }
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
  for (uint32_t k = 1; k < inode_blocks; ++k)
    wr_le64(sb + 0xD8 + 0x28 * k, static_cast<uint64_t>(-1));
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
                         afid_order[i]->in_sce_sys()});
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
        if (!emit(image_blocks_++, block_.data(), false, false))
          return false;
        fill_ = 0;
      }
    }
    return true;
  }

  bool finish_image(uint64_t &out_stored_size) {
    if (fill_ > 0) {
      std::memset(block_.data() + fill_, 0, kBlockSize - fill_);
      if (!emit(image_blocks_++, block_.data(), false, false))
        return false;
      fill_ = 0;
    }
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
  bool emit(uint32_t idx, const uint8_t *plain, bool is_signed, bool is_sb) {
    if ((idx + 1u) * 32u > digests_.size()) {
      digests_.resize((idx + 1024u) * 32u, 0);
      crcs_.resize(idx + 1024u, 0);
    }
    const auto dg = sha3_256(plain, kBlockSize);
    std::memcpy(digests_.data() + idx * 32u, dg.data(), 32);
    std::vector<uint8_t> enc_buf;
    const uint8_t *to_write = plain;
    if (!is_sb) {
      enc_buf.assign(plain, plain + kBlockSize);
      const uint64_t unit =
          is_signed ? (kSignedFlag | static_cast<uint64_t>(idx)) : idx;
      xts_->encrypt_unit(enc_buf.data(), kBlockSize, unit);
      to_write = enc_buf.data();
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
  size_t fill_ = 0;
  uint32_t image_blocks_ = 0;
  std::vector<uint8_t> digests_;
  std::vector<uint32_t> crcs_;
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
  ptr(0xD0, 0x130, 9);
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
  std::memcpy(d.data() + 0x130, "Chunk #0", 8);
  wr_le64(d.data() + 0x148, img_size);
  wr_le64(d.data() + 0x150, img_size);
  wr_le64(d.data() + 0x158, tail_size);
  wr_le64(d.data() + 0x160, 0x21);
  d[0x174] = 1;
  d[0x176] = 1;
  std::memcpy(d.data() + 0x190, "Scenario #0", 11);
  return d;
}

std::vector<uint8_t> make_playgo_ficm(uint32_t file_count) {
  std::vector<uint8_t> d(16u + file_count, 0);
  wr_le32(d.data(), 1);
  wr_le32(d.data() + 8, 16);
  wr_le32(d.data() + 12, file_count);
  return d;
}

std::vector<uint8_t> make_playgo_hash_table(uint32_t chunk_count) {
  static constexpr uint8_t kPrefix[16] = {0x51, 0x4F, 0xA2, 0x26, 0xAB, 0x8A,
                                          0xCA, 0x92, 0x4D, 0xC4, 0x1B, 0xA4,
                                          0x61, 0xB7, 0xBB, 0x09};
  static constexpr uint8_t kEntries[5][8] = {
      {0x8E, 0x54, 0xCB, 0x4D, 0x4A, 0xF6, 0x30, 0x0E},
      {0xF2, 0xBF, 0xF6, 0x27, 0xB9, 0x8F, 0x88, 0x53},
      {0xCB, 0xDC, 0xC6, 0x3E, 0xEC, 0xB3, 0xC4, 0xAE},
      {0x0B, 0xF4, 0xE9, 0xC5, 0xDA, 0xF8, 0xC9, 0xAE},
      {0x4C, 0xF7, 0x0C, 0x08, 0x17, 0x4D, 0xCB, 0xD3}};
  const uint32_t tbl = chunk_count * 8u;
  std::vector<uint8_t> d(0x38u + tbl, 0);
  wr_le32(d.data(), 1);
  wr_le32(d.data() + 4, 0x08000000u);
  wr_le32(d.data() + 8, 0x38u);
  wr_le32(d.data() + 12, tbl);
  d[0x18] = 0x7F;
  d[0x19] = 'F';
  d[0x1A] = 'L';
  d[0x1B] = 'T';
  wr_le32(d.data() + 0x24, chunk_count);
  std::memcpy(d.data() + 0x28, kPrefix, 16);
  for (uint32_t i = 0; i < chunk_count; ++i)
    std::memcpy(d.data() + 0x38u + i * 8u, kEntries[std::min<uint32_t>(i, 4)],
                8);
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

  report("Scanning folder", 0, 0, opts.source_dir);
  std::vector<std::string> raw_dirs;
  std::vector<SourceItem> raw_files;
  if (!collect_tree(opts.source_dir, "", raw_dirs, raw_files)) {
    res.error = "Cannot scan source directory";
    return res;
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
        if (meta_map.find(eid) == meta_map.end())
          meta_map[eid] = {eid, f.abs_path, f.size, {}};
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

  std::vector<uint8_t> param_bytes;
  if (!read_file_all(meta_map[kIdParamJson].abs_path, param_bytes)) {
    res.error = "Cannot read sce_sys/param.json";
    return res;
  }
  std::string cid = opts.content_id;
  std::string content_ver;
  bool upgradable = false;
  {
    max_cjson::Root root(reinterpret_cast<const char *>(param_bytes.data()),
                         param_bytes.size());
    if (!root || !cJSON_IsObject(root.get())) {
      res.error = "Invalid sce_sys/param.json";
      return res;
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
  }
  if (cid.size() != 36) {
    res.error = "Content ID must be 36 characters (check param.json)";
    return res;
  }
  res.content_id = cid;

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
      const uint32_t take =
          static_cast<uint32_t>(std::min<uint64_t>(kSpanSize, length - done));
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
      const int sfd = ::open(pf.abs_path.c_str(), O_RDONLY);
      if (sfd < 0) {
        res.error = "Cannot open source file: " + pf.rel_path;
        cleanup_part();
        return res;
      }
      const bool ok = emit_segment(
          pf.logical_offset, pf.size, raw,
          [sfd](uint64_t off, uint8_t *dst, size_t n) {
            return read_exact_fd(sfd, off, dst, n);
          },
          pf.rel_path);
      ::close(sfd);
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
    if (kv.first != kIdImageDigests && !read_file_all(kv.second.abs_path, kv.second.data)) {
      res.error = "Cannot read metadata file";
      cleanup_part();
      return res;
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
  const uint32_t pg_fcount = static_cast<uint32_t>(plan.files.size() + 3);
  if (meta_map.find(kIdPlayGoChunk) == meta_map.end()) {
    auto ch = make_playgo_chunk(cid, stored_size, mount_sz - stored_size);
    meta_map[kIdPlayGoChunk] = {kIdPlayGoChunk, "", ch.size(), std::move(ch)};
  }
  if (meta_map.find(kIdPlayGoHashTable) == meta_map.end()) {
    auto ht = make_playgo_hash_table(pg_fcount / 2u);
    meta_map[kIdPlayGoHashTable] = {kIdPlayGoHashTable, "", ht.size(),
                                    std::move(ht)};
  }
  if (meta_map.find(kIdPlayGoFicm) == meta_map.end()) {
    auto fc = make_playgo_ficm(pg_fcount);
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
  return res;
}

} // namespace max::daemon::ps5_pkg
