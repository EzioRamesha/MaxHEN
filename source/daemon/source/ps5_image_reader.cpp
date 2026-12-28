/* Copyright (C) 2026 MaxHEN
 *
 * Streaming read-only PS5 container image reader (.exfat, .ffpkg, .ffpfs,
 * .ffpfsc).
 */
#include "ps5_image_reader.hpp"
#include "ps5_pkg_crypto.hpp"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace max::daemon::ps5_pkg {
namespace {

uint16_t rd_le16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
uint32_t rd_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t rd_be64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i)
    v = (v << 8) | static_cast<uint64_t>(p[i]);
  return v;
}
uint64_t rd_le64(const uint8_t *p) {
  return static_cast<uint64_t>(rd_le32(p)) |
         (static_cast<uint64_t>(rd_le32(p + 4)) << 32);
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

bool write_exact_fd(int fd, const uint8_t *src, size_t len) {
  size_t done = 0;
  while (done < len) {
    const ssize_t w = ::write(fd, src + done, len - done);
    if (w <= 0) {
      if (w < 0 && errno == EINTR)
        continue;
      return false;
    }
    done += static_cast<size_t>(w);
  }
  return true;
}

bool ensure_dir_recursive(const std::string &path) {
  if (path.empty())
    return false;
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    cur.push_back(path[i]);
    if (path[i] == '/' && cur.size() > 1)
      (void)::mkdir(cur.c_str(), 0755);
  }
  (void)::mkdir(path.c_str(), 0755);
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool is_safe_entry_name(const std::string &name) {
  return !name.empty() && name != "." && name != ".." &&
         name.find('\0') == std::string::npos &&
         name.find('/') == std::string::npos &&
         name.find('\\') == std::string::npos;
}

uint64_t div_ceil_u64(uint64_t n, uint64_t d) {
  return (n == 0) ? 0 : (1ULL + (n - 1ULL) / d);
}

bool mul_u64_checked(uint64_t a, uint64_t b, uint64_t &out) {
  if (a == 0 || b == 0) {
    out = 0;
    return true;
  }
  if (a > UINT64_MAX / b)
    return false;
  out = a * b;
  return true;
}

bool eq_icase(const std::string &a, const std::string &b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  }
  return true;
}

bool ends_with_icase(const std::string &s, const char *suf) {
  const size_t sl = std::strlen(suf);
  if (s.size() < sl)
    return false;
  return eq_icase(s.substr(s.size() - sl), suf);
}

// ---- ByteSource abstraction (FD or PFSC-backed) -----------------------------
struct ByteSource {
  virtual ~ByteSource() = default;
  virtual uint64_t size() const = 0;
  virtual bool read(uint64_t off, uint8_t *dst, size_t len) = 0;
};

class FdSource final : public ByteSource {
public:
  FdSource(int fd, uint64_t sz) : fd_(fd), size_(sz) {}
  uint64_t size() const override { return size_; }
  bool read(uint64_t off, uint8_t *dst, size_t len) override {
    if (off > size_ || len > size_ - off)
      return false;
    return read_exact_fd(fd_, off, dst, len);
  }

private:
  int fd_;
  uint64_t size_;
};

bool find_exfat_partition_offset(ByteSource &src, uint64_t &out_off) {
  const uint64_t sz = src.size();
  if (sz < 512)
    return false;
  uint8_t sec[512]{};
  if (!src.read(0, sec, 512))
    return false;
  if (std::memcmp(sec + 3, "EXFAT   ", 8) == 0 &&
      rd_le16(sec + 0x1FE) == 0xAA55u) {
    out_off = 0;
    return true;
  }
  auto check_vbr = [&](uint64_t off) {
    if (off + 512 > sz)
      return false;
    uint8_t b[512]{};
    return src.read(off, b, 512) &&
           std::memcmp(b + 3, "EXFAT   ", 8) == 0 &&
           rd_le16(b + 0x1FE) == 0xAA55u;
  };
  // Check GPT at 512 and 4096 sector sizes.
  for (uint32_t ssz : {512u, 4096u}) {
    if (sz < static_cast<uint64_t>(ssz) * 3ULL)
      continue;
    uint8_t gpt[512]{};
    if (src.read(ssz, gpt, sizeof(gpt)) &&
        std::memcmp(gpt, "EFI PART", 8) == 0) {
      const uint64_t ent_lba = rd_le64(gpt + 0x48);
      const uint32_t num_ent = std::min<uint32_t>(rd_le32(gpt + 0x50), 32u);
      const uint32_t ent_sz = rd_le32(gpt + 0x54);
      if (ent_sz >= 128 && ent_sz <= 512) {
        for (uint32_t i = 0; i < num_ent; ++i) {
          uint8_t pe[128]{};
          const uint64_t poff =
              ent_lba * ssz + static_cast<uint64_t>(i) * ent_sz;
          if (!src.read(poff, pe, sizeof(pe)))
            break;
          const uint64_t first_lba = rd_le64(pe + 0x20);
          if (first_lba > 0 && check_vbr(first_lba * ssz)) {
            out_off = first_lba * ssz;
            return true;
          }
        }
      }
    }
  }
  // Check MBR partition table (4 entries at 0x1BE).
  if (rd_le16(sec + 0x1FE) == 0xAA55u) {
    for (int i = 0; i < 4; ++i) {
      const uint8_t *pe = sec + 0x1BE + i * 16;
      const uint8_t ptype = pe[4];
      const uint32_t lba = rd_le32(pe + 8);
      if (ptype == 0 || ptype == 0xEE || lba == 0)
        continue;
      for (uint32_t ssz : {512u, 4096u}) {
        if (check_vbr(static_cast<uint64_t>(lba) * ssz)) {
          out_off = static_cast<uint64_t>(lba) * ssz;
          return true;
        }
      }
    }
  }
  return false;
}

bool find_pfs_superblock_offset(ByteSource &src, uint64_t &out_off) {
  const uint64_t sz = src.size();
  if (sz < 0x1000)
    return false;
  uint8_t hdr[16]{};
  if (src.read(0, hdr, 16) && rd_le64(hdr + 8) == 20130315ULL) {
    out_off = 0;
    return true;
  }
  // Scan backwards in 64 KiB steps for data-first .ffpfsc/.ffpfs images.
  constexpr uint64_t kStep = 0x10000ULL;
  uint64_t pos = (sz >= kStep) ? ((sz - kStep) & ~(kStep - 1ULL)) : 0;
  for (int probe = 0; probe < 4096 && pos >= kStep; ++probe, pos -= kStep) {
    if (src.read(pos, hdr, 16) && rd_le64(hdr) == 2ULL &&
        rd_le64(hdr + 8) == 20130315ULL) {
      out_off = pos;
      return true;
    }
  }
  return false;
}

Ps5ImageFormat detect_from_source(ByteSource &src) {
  uint64_t off = 0;
  if (find_exfat_partition_offset(src, off))
    return Ps5ImageFormat::Exfat;
  if (find_pfs_superblock_offset(src, off))
    return Ps5ImageFormat::Pfs;
  const uint64_t sz = src.size();
  constexpr uint64_t kUfs2MagicOff = 65536ULL + 0x55CULL;
  if (sz >= kUfs2MagicOff + 4) {
    uint8_t m[4]{};
    if (src.read(kUfs2MagicOff, m, 4) && rd_le32(m) == 0x19540119u)
      return Ps5ImageFormat::Ufs2;
  }
  return Ps5ImageFormat::Unknown;
}

// ---- exFAT Reader -----------------------------------------------------------
struct ExfatEntry {
  std::string path;
  bool is_dir = false;
  uint64_t size = 0;
  uint64_t valid_size = 0;
  uint32_t first_cluster = 0;
  bool contiguous = false;
};

class ExfatReader {
public:
  explicit ExfatReader(ByteSource &src) : src_(src) {}

  bool init(std::string &err) {
    if (!find_exfat_partition_offset(src_, part_off_)) {
      err = "Invalid exFAT boot sector";
      return false;
    }
    uint8_t boot[512]{};
    if (!src_.read(part_off_, boot, 512) ||
        std::memcmp(boot + 3, "EXFAT   ", 8) != 0 ||
        rd_le16(boot + 0x1FE) != 0xAA55u) {
      err = "Invalid exFAT boot sector";
      return false;
    }
    const int sec_shift = boot[0x6C];
    const int clu_shift = boot[0x6D];
    if (sec_shift < 9 || sec_shift > 12 || clu_shift > 25 ||
        sec_shift + clu_shift > 25) {
      err = "Invalid exFAT sector/cluster shift";
      return false;
    }
    sector_size_ = 1u << sec_shift;
    cluster_size_ = sector_size_ << clu_shift;
    const uint64_t fat_off =
        part_off_ + static_cast<uint64_t>(rd_le32(boot + 0x50)) * sector_size_;
    const uint64_t fat_bytes =
        static_cast<uint64_t>(rd_le32(boot + 0x54)) * sector_size_;
    heap_off_ =
        part_off_ + static_cast<uint64_t>(rd_le32(boot + 0x58)) * sector_size_;
    cluster_count_ = rd_le32(boot + 0x5C);
    root_cluster_ = rd_le32(boot + 0x60);
    if (cluster_count_ == 0 || cluster_count_ > 0x0FFFFFF0u ||
        root_cluster_ < 2 || root_cluster_ >= cluster_count_ + 2) {
      err = "Invalid exFAT cluster geometry";
      return false;
    }
    const size_t fat_entries = static_cast<size_t>(cluster_count_) + 2u;
    if (fat_off > src_.size() || fat_bytes > src_.size() - fat_off ||
        fat_bytes < static_cast<uint64_t>(fat_entries) * 4ULL ||
        heap_off_ >= src_.size()) {
      err = "Invalid exFAT geometry";
      return false;
    }
    std::vector<uint8_t> raw_fat(fat_entries * 4u);
    if (!src_.read(fat_off, raw_fat.data(), raw_fat.size())) {
      err = "Failed reading exFAT FAT";
      return false;
    }
    fat_.resize(fat_entries);
    for (size_t i = 0; i < fat_.size(); ++i)
      fat_[i] = rd_le32(raw_fat.data() + i * 4);

    std::unordered_set<uint32_t> visited;
    return read_dir("", root_cluster_, 0, false, false, visited, 0, err);
  }

  const std::vector<ExfatEntry> &entries() const { return entries_; }

  bool resolve_clusters(const ExfatEntry &e, std::vector<uint32_t> &clusters,
                        std::string &err) {
    return get_clusters(e.first_cluster, e.size, true, e.contiguous, clusters,
                        err);
  }

  bool read_range(const std::vector<uint32_t> &clusters, uint64_t file_size,
                  uint64_t valid_size, uint64_t off, uint8_t *dst, size_t len) {
    if (off > file_size || len > file_size - off)
      return false;
    const uint64_t vlim = std::min(file_size, valid_size);
    size_t done = 0;
    while (done < len) {
      const uint64_t cur = off + done;
      const size_t cidx = static_cast<size_t>(cur / cluster_size_);
      const size_t coff = static_cast<size_t>(cur % cluster_size_);
      const size_t take = std::min<size_t>(cluster_size_ - coff, len - done);
      if (cur >= vlim) {
        std::memset(dst + done, 0, take);
      } else {
        if (cidx >= clusters.size())
          return false;
        const size_t valid_take = static_cast<size_t>(
            std::min<uint64_t>(take, vlim - cur));
        const uint64_t src_off =
            heap_off_ +
            static_cast<uint64_t>(clusters[cidx] - 2) * cluster_size_ + coff;
        if (!src_.read(src_off, dst + done, valid_take))
          return false;
        if (valid_take < take)
          std::memset(dst + done + valid_take, 0, take - valid_take);
      }
      done += take;
    }
    return true;
  }

  bool read_range(const std::vector<uint32_t> &clusters, uint64_t file_size,
                  uint64_t off, uint8_t *dst, size_t len) {
    return read_range(clusters, file_size, file_size, off, dst, len);
  }

  bool read_file_bytes(const ExfatEntry &e, uint64_t max_bytes,
                       std::vector<uint8_t> &out, std::string &err) {
    out.clear();
    if (e.is_dir || e.size > max_bytes) {
      err = "Invalid exFAT file read size";
      return false;
    }
    out.resize(static_cast<size_t>(e.size));
    if (e.size == 0)
      return true;
    std::vector<uint32_t> clusters;
    if (!get_clusters(e.first_cluster, e.size, true, e.contiguous, clusters,
                      err))
      return false;
    uint64_t pos = 0;
    for (uint32_t c : clusters) {
      const size_t take =
          static_cast<size_t>(std::min<uint64_t>(cluster_size_, e.size - pos));
      const uint64_t off =
          heap_off_ + static_cast<uint64_t>(c - 2) * cluster_size_;
      if (!src_.read(off, out.data() + pos, take)) {
        err = "Failed reading exFAT file data";
        return false;
      }
      pos += take;
    }
    return true;
  }

  bool extract_to_dir(const std::string &dest_dir,
                      const Ps5ImageProgressCb &progress,
                      std::atomic<bool> &cancel, std::string &err) {
    if (!ensure_dir_recursive(dest_dir)) {
      err = "Cannot create staging directory";
      return false;
    }
    uint64_t total_bytes = 0;
    for (const auto &e : entries_) {
      if (!e.is_dir)
        total_bytes += e.size;
    }
    uint64_t done_bytes = 0;
    std::vector<uint8_t> cbuf(cluster_size_);
    for (const auto &e : entries_) {
      if (cancel.load(std::memory_order_acquire)) {
        err = "Cancelled";
        return false;
      }
      const std::string full = dest_dir + "/" + e.path;
      if (e.is_dir) {
        if (!ensure_dir_recursive(full)) {
          err = "Failed creating dir: " + e.path;
          return false;
        }
        continue;
      }
      const size_t sl = full.find_last_of('/');
      if (sl != std::string::npos)
        (void)ensure_dir_recursive(full.substr(0, sl));
      const int out_fd = ::open(full.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
      if (out_fd < 0) {
        err = "Cannot create file: " + e.path;
        return false;
      }
      bool ok = true;
      if (e.size > 0) {
        std::vector<uint32_t> clusters;
        ok = get_clusters(e.first_cluster, e.size, true, e.contiguous, clusters,
                          err);
        uint64_t rem = e.size;
        for (size_t ci = 0; ok && ci < clusters.size(); ++ci) {
          if (cancel.load(std::memory_order_acquire)) {
            ok = false;
            err = "Cancelled";
            break;
          }
          const size_t take =
              static_cast<size_t>(std::min<uint64_t>(cluster_size_, rem));
          const uint64_t off =
              heap_off_ + static_cast<uint64_t>(clusters[ci] - 2) * cluster_size_;
          if (!src_.read(off, cbuf.data(), take) ||
              !write_exact_fd(out_fd, cbuf.data(), take)) {
            ok = false;
            err = "Failed extracting " + e.path;
            break;
          }
          rem -= take;
          done_bytes += take;
          if (progress)
            progress("Extracting exFAT", done_bytes, total_bytes, e.path);
        }
      }
      ::close(out_fd);
      if (!ok)
        return false;
    }
    return true;
  }

  const ExfatEntry *find_icase(const std::string &rel) const {
    for (const auto &e : entries_) {
      if (eq_icase(e.path, rel))
        return &e;
    }
    return nullptr;
  }

private:
  bool get_clusters(uint32_t first, uint64_t size, bool has_len, bool contig,
                    std::vector<uint32_t> &out, std::string &err) {
    out.clear();
    if (first < 2 || first >= fat_.size()) {
      err = "Invalid exFAT first cluster";
      return false;
    }
    if (has_len && size > src_.size()) {
      err = "exFAT entry size exceeds image";
      return false;
    }
    const uint64_t expected = has_len ? div_ceil_u64(size, cluster_size_) : 0;
    if (has_len && expected == 0)
      return true;
    if (contig && has_len) {
      if (static_cast<uint64_t>(first) + expected > fat_.size()) {
        err = "Contiguous exFAT extent out of bounds";
        return false;
      }
      out.reserve(static_cast<size_t>(expected));
      for (uint64_t i = 0; i < expected; ++i)
        out.push_back(first + static_cast<uint32_t>(i));
      return true;
    }
    std::unordered_set<uint32_t> vis;
    uint32_t cur = first;
    while (cur < 0xFFFFFFF8u) {
      if (cur < 2 || cur >= fat_.size() || !vis.insert(cur).second) {
        err = "Invalid or cyclic exFAT FAT chain";
        return false;
      }
      out.push_back(cur);
      if (has_len && out.size() == expected)
        break;
      cur = fat_[cur];
      if (out.size() > cluster_count_) {
        err = "exFAT FAT chain too long";
        return false;
      }
    }
    if (has_len && out.size() != expected) {
      err = "Truncated exFAT FAT chain";
      return false;
    }
    return true;
  }

  bool read_dir(const std::string &parent, uint32_t first, uint64_t len,
                bool has_len, bool contig, std::unordered_set<uint32_t> &vis,
                int depth, std::string &err) {
    if (depth > 128 || !vis.insert(first).second) {
      err = "exFAT directory loop or depth exceeded";
      return false;
    }
    std::vector<uint32_t> clusters;
    if (!get_clusters(first, len, has_len, contig, clusters, err))
      return false;
    const uint64_t raw_len =
        has_len ? len : static_cast<uint64_t>(clusters.size()) * cluster_size_;
    if (raw_len > 64ULL * 1024 * 1024) {
      err = "exFAT directory too large";
      return false;
    }
    std::vector<uint8_t> data(static_cast<size_t>(raw_len));
    uint64_t pos = 0;
    for (uint32_t c : clusters) {
      const size_t take = static_cast<size_t>(
          std::min<uint64_t>(cluster_size_, raw_len - pos));
      const uint64_t off =
          heap_off_ + static_cast<uint64_t>(c - 2) * cluster_size_;
      if (!src_.read(off, data.data() + pos, take)) {
        err = "Failed reading exFAT directory";
        return false;
      }
      pos += take;
    }
    for (size_t off = 0; off + 32 <= data.size();) {
      const uint8_t type = data[off];
      if (type == 0)
        break;
      if (type != 0x85u) {
        off += 32;
        continue;
      }
      const uint8_t sec_cnt = data[off + 1];
      const size_t set_len = static_cast<size_t>(sec_cnt + 1) * 32u;
      if (sec_cnt < 2 || off + set_len > data.size() || data[off + 32] != 0xC0u) {
        err = "Corrupt exFAT file entry set";
        return false;
      }
      const uint16_t attrs = rd_le16(data.data() + off + 4);
      const uint8_t *stm = data.data() + off + 32;
      const uint8_t name_len = stm[3];
      const size_t req_names = (name_len + 14u) / 15u;
      if (req_names > static_cast<size_t>(sec_cnt - 1)) {
        err = "Incomplete exFAT filename entries";
        return false;
      }
      std::string name;
      name.reserve(name_len);
      for (size_t ni = 0; ni < req_names; ++ni) {
        const uint8_t *ne = data.data() + off + (ni + 2) * 32u;
        if (ne[0] != 0xC1u) {
          err = "Missing exFAT filename entry";
          return false;
        }
        for (size_t ch = 0; ch < 15 && name.size() < name_len; ++ch) {
          const uint16_t u16 = rd_le16(ne + 2 + ch * 2);
          if (u16 < 0x80u) {
            name.push_back(static_cast<char>(u16));
          } else if (u16 < 0x800u) {
            name.push_back(static_cast<char>(0xC0u | (u16 >> 6)));
            name.push_back(static_cast<char>(0x80u | (u16 & 0x3Fu)));
          } else {
            name.push_back(static_cast<char>(0xE0u | (u16 >> 12)));
            name.push_back(static_cast<char>(0x80u | ((u16 >> 6) & 0x3Fu)));
            name.push_back(static_cast<char>(0x80u | (u16 & 0x3Fu)));
          }
        }
      }
      if (!is_safe_entry_name(name)) {
        err = "Unsafe exFAT filename";
        return false;
      }
      const bool is_dir = (attrs & 0x10u) != 0;
      const bool no_fat = (stm[1] & 0x02u) != 0;
      const uint32_t child_c = rd_le32(stm + 0x14);
      const uint64_t sz = rd_le64(stm + 0x18);
      const uint64_t raw_vsz = rd_le64(stm + 0x08);
      const uint64_t vsz =
          (raw_vsz == 0 && sz > 0) ? sz : std::min(sz, raw_vsz);
      const std::string full = parent.empty() ? name : (parent + "/" + name);
      entries_.push_back({full, is_dir, sz, vsz, child_c, no_fat});
      if (entries_.size() > 500000) {
        err = "Too many exFAT entries";
        return false;
      }
      if (is_dir && child_c >= 2) {
        if (!read_dir(full, child_c, sz, true, no_fat, vis, depth + 1, err))
          return false;
      }
      off += set_len;
    }
    return true;
  }

  ByteSource &src_;
  uint64_t part_off_ = 0;
  uint32_t sector_size_ = 512;
  uint32_t cluster_size_ = 4096;
  uint64_t heap_off_ = 0;
  uint32_t cluster_count_ = 0;
  uint32_t root_cluster_ = 2;
  std::vector<uint32_t> fat_;
  std::vector<ExfatEntry> entries_;
};

// ---- UFS2 Reader (.ffpkg / .ffpfs) ------------------------------------------
struct Ufs2Entry {
  std::string path;
  bool is_dir = false;
  uint32_t ino = 0;
  uint64_t size = 0;
};

class Ufs2Reader {
public:
  explicit Ufs2Reader(ByteSource &src) : src_(src) {}

  bool init(std::string &err) {
    constexpr uint64_t kSbOff = 65536ULL;
    if (src_.size() < kSbOff + 1536) {
      err = "UFS2 image too small";
      return false;
    }
    uint8_t sb[1536]{};
    if (!src_.read(kSbOff, sb, sizeof(sb)) ||
        rd_le32(sb + 0x55C) != 0x19540119u) {
      err = "Invalid UFS2 superblock";
      return false;
    }
    iblkno_ = rd_le32(sb + 0x10);
    fsize_ = rd_le32(sb + 0x2C);
    bsize_ = rd_le32(sb + 0x30);
    fpg_ = rd_le32(sb + 0x40);
    ipg_ = rd_le32(sb + 0x44);
    ncg_ = rd_le32(sb + 0x48);
    auto is_pow2 = [](uint32_t v) { return v != 0 && (v & (v - 1)) == 0; };
    if (!is_pow2(fsize_) || fsize_ < 512u || fsize_ > 65536u ||
        !is_pow2(bsize_) || bsize_ < fsize_ || bsize_ > 65536u ||
        ipg_ == 0 || fpg_ == 0 || ncg_ == 0) {
      err = "Invalid UFS2 geometry";
      return false;
    }
    std::unordered_set<uint32_t> vis;
    return walk_dir("", 2, vis, 0, err);
  }

  const std::vector<Ufs2Entry> &entries() const { return entries_; }

  bool collect_inode_frags(uint32_t ino, uint64_t size,
                           std::vector<int64_t> &frags, std::string &err) {
    frags.clear();
    if (size == 0)
      return true;
    uint8_t di[256]{};
    if (!read_inode(ino, di, err))
      return false;
    const uint64_t need = (size + bsize_ - 1u) / bsize_;
    if (need > 16777216ULL) {
      err = "UFS2 file too large";
      return false;
    }
    frags.reserve(static_cast<size_t>(need));
    auto push_frag = [&](int64_t f) {
      if (frags.size() < need)
        frags.push_back(f);
    };
    for (int i = 0; i < 12 && frags.size() < need; ++i)
      push_frag(static_cast<int64_t>(rd_le64(di + 0x70 + i * 8)));
    const uint32_t ppb = bsize_ / 8u;
    if (frags.size() < need) {
      const int64_t ind1 = static_cast<int64_t>(rd_le64(di + 0xD0));
      std::vector<uint8_t> ib1(bsize_);
      if (ind1 > 0) {
        if (!read_frag_checked(ind1, ib1.data(), bsize_, err))
          return false;
        for (uint32_t i = 0; i < ppb && frags.size() < need; ++i)
          push_frag(static_cast<int64_t>(rd_le64(ib1.data() + i * 8)));
      } else {
        for (uint32_t i = 0; i < ppb && frags.size() < need; ++i)
          push_frag(0);
      }
    }
    if (frags.size() < need) {
      const int64_t ind2 = static_cast<int64_t>(rd_le64(di + 0xD8));
      std::vector<uint8_t> ib2(bsize_), ib1(bsize_);
      if (ind2 > 0) {
        if (!read_frag_checked(ind2, ib2.data(), bsize_, err))
          return false;
        for (uint32_t i = 0; i < ppb && frags.size() < need; ++i) {
          const int64_t p1 = static_cast<int64_t>(rd_le64(ib2.data() + i * 8));
          if (p1 <= 0) {
            for (uint32_t j = 0; j < ppb && frags.size() < need; ++j)
              push_frag(0);
            continue;
          }
          if (!read_frag_checked(p1, ib1.data(), bsize_, err))
            return false;
          for (uint32_t j = 0; j < ppb && frags.size() < need; ++j)
            push_frag(static_cast<int64_t>(rd_le64(ib1.data() + j * 8)));
        }
      } else {
        for (uint64_t i = 0; i < static_cast<uint64_t>(ppb) * ppb && frags.size() < need; ++i)
          push_frag(0);
      }
    }
    if (frags.size() < need) {
      const int64_t ind3 = static_cast<int64_t>(rd_le64(di + 0xE0));
      if (ind3 > 0) {
        std::vector<uint8_t> ib3(bsize_), ib2(bsize_), ib1(bsize_);
        if (!read_frag_checked(ind3, ib3.data(), bsize_, err))
          return false;
        for (uint32_t k = 0; k < ppb && frags.size() < need; ++k) {
          const int64_t p2 = static_cast<int64_t>(rd_le64(ib3.data() + k * 8));
          if (p2 <= 0) {
            for (uint64_t i = 0; i < static_cast<uint64_t>(ppb) * ppb && frags.size() < need; ++i)
              push_frag(0);
            continue;
          }
          if (!read_frag_checked(p2, ib2.data(), bsize_, err))
            return false;
          for (uint32_t i = 0; i < ppb && frags.size() < need; ++i) {
            const int64_t p1 = static_cast<int64_t>(rd_le64(ib2.data() + i * 8));
            if (p1 <= 0) {
              for (uint32_t j = 0; j < ppb && frags.size() < need; ++j)
                push_frag(0);
              continue;
            }
            if (!read_frag_checked(p1, ib1.data(), bsize_, err))
              return false;
            for (uint32_t j = 0; j < ppb && frags.size() < need; ++j)
              push_frag(static_cast<int64_t>(rd_le64(ib1.data() + j * 8)));
          }
        }
      } else {
        const uint64_t span3 = static_cast<uint64_t>(ppb) * ppb * ppb;
        for (uint64_t i = 0; i < span3 && frags.size() < need; ++i)
          push_frag(0);
      }
    }
    return frags.size() == need;
  }

  bool read_range(const std::vector<int64_t> &frags, uint64_t file_size,
                  uint64_t off, uint8_t *dst, size_t len) {
    if (off > file_size || len > file_size - off)
      return false;
    size_t done = 0;
    while (done < len) {
      const uint64_t cur = off + done;
      const size_t bidx = static_cast<size_t>(cur / bsize_);
      const size_t boff = static_cast<size_t>(cur % bsize_);
      if (bidx >= frags.size())
        return false;
      const size_t take = std::min<size_t>(bsize_ - boff, len - done);
      if (frags[bidx] <= 0) {
        std::memset(dst + done, 0, take);
      } else {
        uint64_t src_off = 0;
        if (!mul_u64_checked(static_cast<uint64_t>(frags[bidx]), fsize_, src_off) ||
            src_off > UINT64_MAX - boff ||
            !src_.read(src_off + boff, dst + done, take)) {
          return false;
        }
      }
      done += take;
    }
    return true;
  }

  const Ufs2Entry *find_icase(const std::string &rel) const {
    for (const auto &e : entries_) {
      if (eq_icase(e.path, rel))
        return &e;
    }
    return nullptr;
  }

  bool read_file_bytes(const Ufs2Entry &e, uint64_t max_bytes,
                       std::vector<uint8_t> &out, std::string &err) {
    out.clear();
    if (e.is_dir || e.size > max_bytes) {
      err = "Invalid UFS2 file size";
      return false;
    }
    out.resize(static_cast<size_t>(e.size));
    if (e.size == 0)
      return true;
    uint64_t pos = 0;
    return stream_inode(
        e.ino, e.size,
        [&](const uint8_t *d, size_t n) {
          std::memcpy(out.data() + pos, d, n);
          pos += n;
          return true;
        },
        err);
  }

  bool extract_entry_to_file(const Ufs2Entry &e, const std::string &dest_path,
                             const Ps5ImageProgressCb &progress,
                             uint64_t &done_bytes, uint64_t total_bytes,
                             std::atomic<bool> &cancel, std::string &err) {
    const int fd = ::open(dest_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
      err = "Cannot create file: " + dest_path;
      return false;
    }
    const bool ok = stream_inode(
        e.ino, e.size,
        [&](const uint8_t *d, size_t n) {
          if (cancel.load(std::memory_order_acquire)) {
            err = "Cancelled";
            return false;
          }
          if (!write_exact_fd(fd, d, n)) {
            err = "Failed writing " + e.path;
            return false;
          }
          done_bytes += n;
          if (progress)
            progress("Extracting UFS2", done_bytes, total_bytes, e.path);
          return true;
        },
        err);
    ::close(fd);
    return ok;
  }

  bool extract_to_dir(const std::string &dest_dir,
                      const Ps5ImageProgressCb &progress,
                      std::atomic<bool> &cancel, std::string &err) {
    if (!ensure_dir_recursive(dest_dir)) {
      err = "Cannot create staging directory";
      return false;
    }
    uint64_t total_bytes = 0;
    for (const auto &e : entries_) {
      if (!e.is_dir)
        total_bytes += e.size;
    }
    uint64_t done_bytes = 0;
    for (const auto &e : entries_) {
      const std::string full = dest_dir + "/" + e.path;
      if (e.is_dir) {
        if (!ensure_dir_recursive(full)) {
          err = "Cannot create directory: " + e.path;
          return false;
        }
        continue;
      }
      const size_t sl = full.find_last_of('/');
      if (sl != std::string::npos)
        (void)ensure_dir_recursive(full.substr(0, sl));
      if (!extract_entry_to_file(e, full, progress, done_bytes, total_bytes,
                                 cancel, err))
        return false;
    }
    return true;
  }

private:
  bool read_inode(uint32_t ino, uint8_t dinode[256], std::string &err) {
    const uint32_t cg = ino / ipg_;
    const uint32_t idx = ino % ipg_;
    if (cg >= ncg_) {
      err = "UFS2 inode out of range";
      return false;
    }
    uint64_t cg_base_frags = 0, cg_base_bytes = 0, off = 0;
    if (!mul_u64_checked(cg, fpg_, cg_base_frags) ||
        cg_base_frags > UINT64_MAX - iblkno_ ||
        !mul_u64_checked(cg_base_frags + iblkno_, fsize_, cg_base_bytes) ||
        !mul_u64_checked(idx, 256ULL, off) ||
        cg_base_bytes > UINT64_MAX - off) {
      err = "UFS2 inode offset overflow";
      return false;
    }
    if (!src_.read(cg_base_bytes + off, dinode, 256)) {
      err = "Failed reading UFS2 inode";
      return false;
    }
    return true;
  }

  bool read_frag_checked(int64_t frag, uint8_t *dst, size_t len,
                         std::string &err) {
    if (frag <= 0) {
      std::memset(dst, 0, len);
      return true;
    }
    uint64_t off = 0;
    if (!mul_u64_checked(static_cast<uint64_t>(frag), fsize_, off) ||
        !src_.read(off, dst, len)) {
      err = "Failed reading UFS2 block";
      return false;
    }
    return true;
  }

  bool stream_inode(uint32_t ino, uint64_t size,
                    const std::function<bool(const uint8_t *, size_t)> &sink,
                    std::string &err) {
    uint8_t di[256]{};
    if (!read_inode(ino, di, err))
      return false;
    uint64_t rem = size;
    std::vector<uint8_t> blk(bsize_);
    auto emit_frag = [&](int64_t frag) -> bool {
      if (rem == 0)
        return true;
      const size_t take =
          static_cast<size_t>(std::min<uint64_t>(bsize_, rem));
      if (!read_frag_checked(frag, blk.data(), take, err))
        return false;
      if (!sink(blk.data(), take))
        return false;
      rem -= take;
      return true;
    };
    for (int i = 0; i < 12 && rem > 0; ++i) {
      const int64_t frag = static_cast<int64_t>(rd_le64(di + 0x70 + i * 8));
      if (!emit_frag(frag))
        return false;
    }
    const uint32_t ptrs_per_blk = bsize_ / 8u;
    if (rem > 0) {
      const int64_t ind1 = static_cast<int64_t>(rd_le64(di + 0xD0));
      if (ind1 > 0) {
        std::vector<uint8_t> ib1(bsize_);
        if (!read_frag_checked(ind1, ib1.data(), bsize_, err))
          return false;
        for (uint32_t i = 0; i < ptrs_per_blk && rem > 0; ++i) {
          if (!emit_frag(static_cast<int64_t>(rd_le64(ib1.data() + i * 8))))
            return false;
        }
      }
    }
    if (rem > 0) {
      const int64_t ind2 = static_cast<int64_t>(rd_le64(di + 0xD8));
      if (ind2 > 0) {
        std::vector<uint8_t> ib2(bsize_), ib1(bsize_);
        if (!read_frag_checked(ind2, ib2.data(), bsize_, err))
          return false;
        for (uint32_t i = 0; i < ptrs_per_blk && rem > 0; ++i) {
          const int64_t p1 = static_cast<int64_t>(rd_le64(ib2.data() + i * 8));
          if (p1 <= 0) {
            for (uint32_t j = 0; j < ptrs_per_blk && rem > 0; ++j) {
              if (!emit_frag(0))
                return false;
            }
            continue;
          }
          if (!read_frag_checked(p1, ib1.data(), bsize_, err))
            return false;
          for (uint32_t j = 0; j < ptrs_per_blk && rem > 0; ++j) {
            if (!emit_frag(static_cast<int64_t>(rd_le64(ib1.data() + j * 8))))
              return false;
          }
        }
      }
    }
    if (rem > 0) {
      const int64_t ind3 = static_cast<int64_t>(rd_le64(di + 0xE0));
      if (ind3 > 0) {
        std::vector<uint8_t> ib3(bsize_), ib2(bsize_), ib1(bsize_);
        if (!read_frag_checked(ind3, ib3.data(), bsize_, err))
          return false;
        for (uint32_t k = 0; k < ptrs_per_blk && rem > 0; ++k) {
          const int64_t p2 = static_cast<int64_t>(rd_le64(ib3.data() + k * 8));
          if (p2 <= 0) {
            for (uint32_t i = 0; i < ptrs_per_blk * ptrs_per_blk && rem > 0; ++i) {
              if (!emit_frag(0))
                return false;
            }
            continue;
          }
          if (!read_frag_checked(p2, ib2.data(), bsize_, err))
            return false;
          for (uint32_t i = 0; i < ptrs_per_blk && rem > 0; ++i) {
            const int64_t p1 = static_cast<int64_t>(rd_le64(ib2.data() + i * 8));
            if (p1 <= 0) {
              for (uint32_t j = 0; j < ptrs_per_blk && rem > 0; ++j) {
                if (!emit_frag(0))
                  return false;
              }
              continue;
            }
            if (!read_frag_checked(p1, ib1.data(), bsize_, err))
              return false;
            for (uint32_t j = 0; j < ptrs_per_blk && rem > 0; ++j) {
              if (!emit_frag(static_cast<int64_t>(rd_le64(ib1.data() + j * 8))))
                return false;
            }
          }
        }
      }
    }
    if (rem > 0) {
      err = "UFS2 file exceeds triple-indirect capacity";
      return false;
    }
    return true;
  }

  bool walk_dir(const std::string &parent, uint32_t ino,
                std::unordered_set<uint32_t> &vis, int depth, std::string &err) {
    if (depth > 128 || !vis.insert(ino).second) {
      err = "UFS2 directory loop or depth exceeded";
      return false;
    }
    uint8_t di[256]{};
    if (!read_inode(ino, di, err))
      return false;
    const uint64_t dir_sz = rd_le64(di + 0x10);
    if (dir_sz > 32ULL * 1024 * 1024) {
      err = "UFS2 directory too large";
      return false;
    }
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(dir_sz));
    if (!stream_inode(
            ino, dir_sz,
            [&](const uint8_t *d, size_t n) {
              raw.insert(raw.end(), d, d + n);
              return true;
            },
            err))
      return false;

    for (size_t off = 0; off + 8 <= raw.size();) {
      const uint32_t child_ino = rd_le32(raw.data() + off);
      const uint16_t reclen = rd_le16(raw.data() + off + 4);
      const uint8_t ftype = raw[off + 6];
      const uint8_t namlen = raw[off + 7];
      if (reclen < 8 || off + reclen > raw.size())
        break;
      if (child_ino != 0 && namlen > 0 && 8u + namlen <= reclen) {
        const std::string name(
            reinterpret_cast<const char *>(raw.data() + off + 8), namlen);
        if (name != "." && name != "..") {
          if (!is_safe_entry_name(name)) {
            err = "Unsafe UFS2 filename";
            return false;
          }
          uint8_t cdi[256]{};
          if (!read_inode(child_ino, cdi, err))
            return false;
          const uint16_t cmode = rd_le16(cdi);
          const bool is_dir = ((cmode & 0xF000u) == 0x4000u) || (ftype == 4);
          const uint64_t csz = rd_le64(cdi + 0x10);
          const std::string full = parent.empty() ? name : (parent + "/" + name);
          entries_.push_back({full, is_dir, child_ino, csz});
          if (entries_.size() > 500000) {
            err = "Too many UFS2 entries";
            return false;
          }
          if (is_dir && !walk_dir(full, child_ino, vis, depth + 1, err))
            return false;
        }
      }
      off += reclen;
    }
    return true;
  }

  ByteSource &src_;
  uint32_t iblkno_ = 0;
  uint32_t fsize_ = 0;
  uint32_t bsize_ = 0;
  uint32_t fpg_ = 0;
  uint32_t ipg_ = 0;
  uint32_t ncg_ = 0;
  std::vector<Ufs2Entry> entries_;
};

// ---- Unsigned PFS + PFSC Reader (.ffpfsc) -----------------------------------
struct PfscStream {
  ByteSource *src = nullptr;
  uint64_t base_off = 0;
  uint64_t content_len = 0;
  uint32_t block_size = 0x10000u;
  uint64_t data_off = 0;
  std::vector<uint64_t> offsets;

  bool init(ByteSource &s, uint64_t pfs_base, uint64_t len, std::string &err) {
    src = &s;
    base_off = pfs_base;
    content_len = len;
    if (base_off > s.size() || len > s.size() - base_off || len < 0x30u) {
      err = "PFSC header out of bounds";
      return false;
    }
    uint8_t hdr[0x30]{};
    if (!src->read(base_off, hdr, sizeof(hdr)) ||
        rd_le32(hdr) != 0x43534650u || rd_le32(hdr + 4) != 0 ||
        rd_le32(hdr + 8) != 6u) {
      err = "Invalid PFSC header";
      return false;
    }
    block_size = rd_le32(hdr + 0x0C);
    const uint64_t tbl_off = rd_le64(hdr + 0x18);
    data_off = rd_le64(hdr + 0x20);
    const uint64_t logical_len = rd_le64(hdr + 0x28);
    if (block_size != 0x10000u || data_off < 0x10000u || data_off > len ||
        (logical_len % block_size) != 0) {
      err = "Unsupported PFSC geometry";
      return false;
    }
    const uint64_t nblocks = logical_len / block_size;
    if (nblocks > 16777216ULL || tbl_off > data_off ||
        (nblocks + 1) * 8ULL > data_off - tbl_off ||
        tbl_off > len || (nblocks + 1) * 8ULL > len - tbl_off) {
      err = "Invalid PFSC offset table";
      return false;
    }
    std::vector<uint8_t> raw_tbl(static_cast<size_t>((nblocks + 1) * 8u));
    if (!src->read(base_off + tbl_off, raw_tbl.data(), raw_tbl.size())) {
      err = "Failed reading PFSC offset table";
      return false;
    }
    offsets.resize(static_cast<size_t>(nblocks + 1));
    for (size_t i = 0; i < offsets.size(); ++i) {
      uint64_t off_val = rd_le64(raw_tbl.data() + i * 8);
      if (i + 1 == offsets.size())
        off_val &= 0x7FFFFFFFFFFFFFFFULL; // PFSC v2 end marker sets top bit
      offsets[i] = off_val;
      if (offsets[i] < data_off || offsets[i] > len ||
          (i > 0 && offsets[i] < offsets[i - 1])) {
        err = "Invalid PFSC block offset";
        return false;
      }
    }
    return true;
  }

  bool read_block(size_t idx, std::vector<uint8_t> &out, std::string &err) const {
    if (idx + 1 >= offsets.size()) {
      err = "PFSC block index out of range";
      return false;
    }
    const uint64_t first = offsets[idx];
    const uint64_t next = offsets[idx + 1];
    if (next <= first || next - first > block_size || base_off > src->size() || next > src->size() - base_off) {
      err = "Invalid PFSC block bounds";
      return false;
    }
    const size_t stored_sz = static_cast<size_t>(next - first);
    out.resize(block_size);
    if (stored_sz == block_size)
      return src->read(base_off + first, out.data(), block_size);

    std::vector<uint8_t> comp(stored_sz);
    if (!src->read(base_off + first, comp.data(), stored_sz)) {
      err = "Failed reading compressed PFSC block";
      return false;
    }
    const size_t dec = tinfl_decompress_mem_to_mem(
        out.data(), block_size, comp.data(), stored_sz,
        TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (dec == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
      err = "Failed decompressing PFSC block";
      return false;
    }
    if (dec < block_size)
      std::memset(out.data() + dec, 0, block_size - dec);
    return true;
  }

  bool decode_to_file(const std::string &dest_path,
                      const Ps5ImageProgressCb &progress,
                      std::atomic<bool> &cancel, std::string &err) const {
    const int fd = ::open(dest_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
      err = "Cannot create temp image file";
      return false;
    }
    uint64_t written = 0;
    std::vector<uint8_t> blk;
    bool ok = true;
    for (size_t i = 0; i + 1 < offsets.size() && written < content_len; ++i) {
      if (cancel.load(std::memory_order_acquire)) {
        ok = false;
        err = "Cancelled";
        break;
      }
      if (!read_block(i, blk, err)) {
        ok = false;
        break;
      }
      const size_t take = static_cast<size_t>(
          std::min<uint64_t>(block_size, content_len - written));
      if (!write_exact_fd(fd, blk.data(), take)) {
        ok = false;
        err = "Failed writing decoded PFSC block";
        break;
      }
      written += take;
      if (progress && ((i & 63u) == 0 || written == content_len))
        progress("Decompressing FFPFSC", written, content_len, "PFSC");
    }
    ::close(fd);
    return ok;
  }
};

class PfscByteSource final : public ByteSource {
public:
  explicit PfscByteSource(PfscStream p) : pfsc_(std::move(p)) {}
  uint64_t size() const override { return pfsc_.content_len; }
  bool read(uint64_t off, uint8_t *dst, size_t len) override {
    if (off > pfsc_.content_len || len > pfsc_.content_len - off)
      return false;
    size_t done = 0;
    std::string dummy;
    while (done < len) {
      const size_t bidx = static_cast<size_t>((off + done) / pfsc_.block_size);
      const size_t boff = static_cast<size_t>((off + done) % pfsc_.block_size);
      if (bidx != cached_idx_) {
        if (!pfsc_.read_block(bidx, cached_blk_, dummy))
          return false;
        cached_idx_ = bidx;
      }
      const size_t take = std::min(len - done, pfsc_.block_size - boff);
      std::memcpy(dst + done, cached_blk_.data() + boff, take);
      done += take;
    }
    return true;
  }

private:
  PfscStream pfsc_;
  size_t cached_idx_ = static_cast<size_t>(-1);
  std::vector<uint8_t> cached_blk_;
};

struct PfsEntry {
  std::string path;
  uint64_t size = 0;
  bool is_dir = false;
  uint32_t ino = 0;
};

class UnsignedPfsReader {
public:
  explicit UnsignedPfsReader(ByteSource &src) : src_(src) {}

  bool init(std::string &err) {
    if (!find_pfs_superblock_offset(src_, sb_off_)) {
      err = "Invalid unsigned PFS superblock";
      return false;
    }
    uint8_t sb[0x100]{};
    if (!src_.read(sb_off_, sb, sizeof(sb)) || rd_le64(sb + 8) != 20130315ULL) {
      err = "Invalid unsigned PFS superblock";
      return false;
    }
    bsz_ = rd_le32(sb + 0x20);
    if (bsz_ == 0 || (bsz_ & (bsz_ - 1)) != 0 || bsz_ > 0x100000u) {
      err = "Unsupported PFS block size";
      return false;
    }
    inode_start_blk_ = rd_le64(sb + 0x28);
    inode_count_ = rd_le64(sb + 0x30);
    inode_blocks_ = rd_le64(sb + 0x40);
    const uint16_t mode_flags = rd_le16(sb + 0x1C);
    if (inode_blocks_ == 0 || inode_count_ == 0 ||
        sb_off_ + (inode_start_blk_ + inode_blocks_) * bsz_ > src_.size()) {
      err = "Invalid PFS inode table geometry";
      return false;
    }
    // DinodeS32 (0x2C8) vs DinodeD32 (0xA8)
    const uint64_t per_blk_s32 = bsz_ / 0x2C8u;
    const bool is_s32 =
        ((mode_flags & 0xFFu) == 0x18u) ||
        (inode_count_ <= inode_blocks_ * per_blk_s32 && sb[0x1A] == 1);
    dinode_sz_ = is_s32 ? 0x2C8u : 0xA8u;
    is_s32_ = is_s32;
    inodes_per_blk_ = bsz_ / dinode_sz_;
    if (inodes_per_blk_ == 0) {
      err = "Invalid PFS dinode size";
      return false;
    }

    // Super-root is inode 0; find "uroot" entry.
    uint32_t uroot_ino = 0;
    std::vector<uint8_t> sr_data;
    if (!read_inode_all(0, sr_data, err))
      return false;
    auto sr_ents = parse_dirents(sr_data);
    for (const auto &de : sr_ents) {
      if (de.name == "uroot") {
        uroot_ino = de.ino;
        break;
      }
    }
    if (uroot_ino == 0) {
      err = "Missing uroot in unsigned PFS";
      return false;
    }
    return walk_dir(uroot_ino, "", 0, err);
  }

  const std::vector<PfsEntry> &entries() const { return entries_; }

  const PfsEntry *find_icase(const std::string &rel) const {
    for (const auto &e : entries_) {
      if (eq_icase(e.path, rel))
        return &e;
    }
    return nullptr;
  }

  bool read_inode_range(uint32_t ino, uint64_t file_sz, uint64_t off,
                        uint8_t *dst, size_t len) {
    if (off > file_sz || len > file_sz - off)
      return false;
    if (len == 0)
      return true;
    std::vector<uint32_t> blks;
    std::string dummy;
    if (!collect_blocks(ino, file_sz, blks, dummy))
      return false;
    const bool abs_blocks = (sb_off_ > 0 && is_s32_);
    size_t done = 0;
    while (done < len) {
      const uint64_t cur = off + done;
      const size_t bi = static_cast<size_t>(cur / bsz_);
      const size_t bo = static_cast<size_t>(cur % bsz_);
      const size_t take = std::min<size_t>(len - done, bsz_ - bo);
      if (bi >= blks.size() || (!abs_blocks && blks[bi] == 0)) {
        std::memset(dst + done, 0, take);
      } else {
        const uint64_t phys =
            (abs_blocks ? 0ULL : sb_off_) +
            static_cast<uint64_t>(blks[bi]) * bsz_ + bo;
        if (phys + take > src_.size() || !src_.read(phys, dst + done, take))
          return false;
      }
      done += take;
    }
    return true;
  }

  bool extract_entry_to_file(const PfsEntry &e, const std::string &dst_path,
                             const Ps5ImageProgressCb &progress,
                             uint64_t &done_bytes, uint64_t total_bytes,
                             const std::atomic<bool> &cancel,
                             std::string &err) {
    const int out = ::open(dst_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
      err = "Cannot create " + dst_path;
      return false;
    }
    std::vector<uint8_t> buf(262144);
    uint64_t off = 0;
    bool ok = true;
    while (off < e.size) {
      if (cancel.load()) {
        ok = false;
        err = "Cancelled";
        break;
      }
      const size_t take =
          static_cast<size_t>(std::min<uint64_t>(buf.size(), e.size - off));
      if (!read_inode_range(e.ino, e.size, off, buf.data(), take) ||
          !write_exact_fd(out, buf.data(), take)) {
        ok = false;
        err = "Failed reading/writing PFS file " + e.path;
        break;
      }
      off += take;
      done_bytes += take;
      if (progress)
        progress("Extracting PFS", done_bytes, total_bytes, e.path);
    }
    ::close(out);
    return ok;
  }

  bool extract_to_dir(const std::string &dest_dir,
                      const Ps5ImageProgressCb &progress,
                      const std::atomic<bool> &cancel, std::string &err) {
    if (!ensure_dir_recursive(dest_dir)) {
      err = "Cannot create destination directory";
      return false;
    }
    uint64_t total = 0;
    for (const auto &e : entries_) {
      if (!e.is_dir)
        total += e.size;
    }
    uint64_t done = 0;
    for (const auto &e : entries_) {
      if (cancel.load()) {
        err = "Cancelled";
        return false;
      }
      const std::string out_p = dest_dir + "/" + e.path;
      if (e.is_dir) {
        if (!ensure_dir_recursive(out_p)) {
          err = "Cannot create directory " + out_p;
          return false;
        }
        continue;
      }
      const size_t sl = out_p.find_last_of('/');
      if (sl != std::string::npos &&
          !ensure_dir_recursive(out_p.substr(0, sl))) {
        err = "Cannot create parent directory for " + out_p;
        return false;
      }
      if (!extract_entry_to_file(e, out_p, progress, done, total, cancel, err))
        return false;
    }
    return true;
  }

private:
  struct DirentItem {
    uint32_t ino = 0;
    uint32_t type = 0;
    std::string name;
  };

  bool read_dinode(uint32_t ino, std::vector<uint8_t> &di, std::string &err) {
    if (ino >= inode_count_) {
      err = "PFS inode out of range";
      return false;
    }
    const uint64_t blk = inode_start_blk_ + (ino / inodes_per_blk_);
    const uint64_t off =
        sb_off_ + blk * bsz_ + (ino % inodes_per_blk_) * dinode_sz_;
    di.resize(dinode_sz_);
    if (!src_.read(off, di.data(), dinode_sz_)) {
      err = "Failed reading PFS dinode";
      return false;
    }
    return true;
  }

  bool collect_blocks(uint32_t ino, uint64_t &out_sz,
                      std::vector<uint32_t> &blks, std::string &err) {
    std::vector<uint8_t> di;
    if (!read_dinode(ino, di, err))
      return false;
    out_sz = rd_le64(di.data() + 8);
    const uint32_t need =
        static_cast<uint32_t>((out_sz + bsz_ - 1) / bsz_);
    blks.clear();
    if (need == 0)
      return true;
    blks.reserve(need);
    const size_t dir_off = is_s32_ ? 0x8Cu : 0x64u;
    const size_t dir_stride = is_s32_ ? 36u : 4u;
    const uint32_t flags = rd_le32(di.data() + 4);
    const bool contiguous_hint = (flags & 0x20u) != 0; // contiguous bit
    for (size_t i = 0; i < 12 && blks.size() < need; ++i) {
      const uint32_t b = rd_le32(di.data() + dir_off + i * dir_stride);
      blks.push_back(b);
    }
    if (blks.size() < need) {
      if (is_s32_ || contiguous_hint ||
          (blks.size() >= 2 && blks[0] > 0 && blks[1] == 0)) {
        // Contiguous extent starting at blks[0]
        const uint32_t base = blks[0];
        blks.resize(need);
        for (uint32_t i = 0; i < need; ++i)
          blks[i] = base + i;
        return true;
      }
      // Indirect blocks for DinodeD32 (offset 0x94, 5 indirect slots)
      const uint32_t ptrs_per_blk = bsz_ / 4u;
      const uint32_t ind0 = rd_le32(di.data() + 0x94u);
      if (ind0 > 0) {
        std::vector<uint8_t> ib(bsz_);
        if (src_.read(static_cast<uint64_t>(ind0) * bsz_, ib.data(), bsz_)) {
          for (uint32_t i = 0; i < ptrs_per_blk && blks.size() < need; ++i)
            blks.push_back(rd_le32(ib.data() + i * 4));
        }
      }
      const uint32_t ind1 = rd_le32(di.data() + 0x98u);
      if (blks.size() < need && ind1 > 0) {
        std::vector<uint8_t> ib1(bsz_), ib2(bsz_);
        if (src_.read(static_cast<uint64_t>(ind1) * bsz_, ib1.data(), bsz_)) {
          for (uint32_t j = 0; j < ptrs_per_blk && blks.size() < need; ++j) {
            const uint32_t sub = rd_le32(ib1.data() + j * 4);
            if (sub == 0) {
              for (uint32_t k = 0; k < ptrs_per_blk && blks.size() < need; ++k)
                blks.push_back(0);
              continue;
            }
            if (!src_.read(static_cast<uint64_t>(sub) * bsz_, ib2.data(), bsz_))
              break;
            for (uint32_t k = 0; k < ptrs_per_blk && blks.size() < need; ++k)
              blks.push_back(rd_le32(ib2.data() + k * 4));
          }
        }
      }
    }
    return true;
  }

  bool read_inode_all(uint32_t ino, std::vector<uint8_t> &out,
                      std::string &err) {
    std::vector<uint8_t> di;
    if (!read_dinode(ino, di, err))
      return false;
    const uint64_t sz = rd_le64(di.data() + 8);
    if (sz > 64ULL * 1024 * 1024) {
      err = "PFS directory metadata too large";
      return false;
    }
    out.resize(static_cast<size_t>(sz));
    return sz == 0 || read_inode_range(ino, sz, 0, out.data(), out.size());
  }

  std::vector<DirentItem> parse_dirents(const std::vector<uint8_t> &buf) const {
    std::vector<DirentItem> out;
    size_t pos = 0;
    while (pos + 16 <= buf.size()) {
      const uint32_t ino = rd_le32(buf.data() + pos);
      const uint32_t type = rd_le32(buf.data() + pos + 4);
      const uint32_t nlen = rd_le32(buf.data() + pos + 8);
      const uint32_t esz = rd_le32(buf.data() + pos + 12);
      if (esz < 16 || pos + esz > buf.size())
        break;
      if (ino != 0 && nlen > 0 && 16u + nlen <= esz) {
        std::string nm(reinterpret_cast<const char *>(buf.data() + pos + 16),
                       nlen);
        out.push_back({ino, type, std::move(nm)});
      }
      pos += esz;
    }
    return out;
  }

  bool walk_dir(uint32_t ino, const std::string &prefix, int depth,
                std::string &err) {
    if (depth > 48) {
      err = "PFS directory nesting too deep";
      return false;
    }
    std::vector<uint8_t> dbuf;
    if (!read_inode_all(ino, dbuf, err))
      return false;
    for (const auto &de : parse_dirents(dbuf)) {
      if (de.name == "." || de.name == "..")
        continue;
      const std::string rel =
          prefix.empty() ? de.name : (prefix + "/" + de.name);
      if (de.type == 3) {
        entries_.push_back({rel, 0, true, de.ino});
        if (!walk_dir(de.ino, rel, depth + 1, err))
          return false;
      } else if (de.type == 2) {
        std::vector<uint8_t> di;
        if (!read_dinode(de.ino, di, err))
          return false;
        entries_.push_back({rel, rd_le64(di.data() + 8), false, de.ino});
      }
    }
    return true;
  }

  ByteSource &src_;
  uint64_t sb_off_ = 0;
  uint32_t bsz_ = 0x10000u;
  uint64_t inode_start_blk_ = 1;
  uint64_t inode_count_ = 0;
  uint64_t inode_blocks_ = 0;
  uint32_t dinode_sz_ = 0x2C8u;
  uint32_t inodes_per_blk_ = 1;
  bool is_s32_ = true;
  std::vector<PfsEntry> entries_;
};

class PfsChildSource final : public ByteSource {
public:
  PfsChildSource(UnsignedPfsReader *rd, uint32_t ino, uint64_t sz)
      : rd_(rd), ino_(ino), sz_(sz) {}
  uint64_t size() const override { return sz_; }
  bool read(uint64_t off, uint8_t *dst, size_t len) override {
    return rd_->read_inode_range(ino_, sz_, off, dst, len);
  }

private:
  UnsignedPfsReader *rd_;
  uint32_t ino_;
  uint64_t sz_;
};

// Locate the PFSC payload inside an unsigned PFS (.ffpfsc) image:
// FfpfscImage places DinodeS32 #3 (inode 3 at offset 0x10000 + 3 * 0x2C8) with
// size at +0x08 and first direct block at +0x6C+32 (0x8C), or we scan for
// "PFSC" on block boundaries.
bool open_ffpfsc_payload(ByteSource &src, PfscStream &out, std::string &err) {
  if (src.size() < 0x30000ULL) {
    err = "FFPFSC image too small";
    return false;
  }
  uint8_t sb[0x100]{};
  if (!src.read(0, sb, sizeof(sb)) || rd_le64(sb + 8) != 20130315ULL) {
    err = "Invalid unsigned PFS superblock";
    return false;
  }
  const uint32_t bsz = rd_le32(sb + 0x20);
  if (bsz != 0x10000u) {
    err = "Unsupported PFS block size";
    return false;
  }
  // Inode 3 (payload) in block 1 (DinodeS32 size 0x2C8)
  uint8_t di[0x2C8]{};
  if (src.read(bsz + 3u * 0x2C8u, di, sizeof(di))) {
    const uint64_t comp_sz = rd_le64(di + 0x08);
    const uint64_t logical_sz = rd_le64(di + 0x10);
    const uint32_t start_blk = rd_le32(di + 0x6C + 32);
    const uint64_t base_off = static_cast<uint64_t>(start_blk) * bsz;
    if (start_blk > 0 && base_off < src.size()) {
      uint8_t pm[4]{};
      if (src.read(base_off, pm, 4) && rd_le32(pm) == 0x43534650u) {
        const uint64_t use_len =
            (logical_sz > 0 && logical_sz <= src.size()) ? logical_sz : comp_sz;
        return out.init(src, base_off, use_len, err);
      }
    }
  }
  err = "Cannot locate PFSC payload in FFPFSC image";
  return false;
}

Ps5ImageInspectResult inspect_source(ByteSource &src, int depth,
                                     std::vector<uint8_t> *out_icon_png) {
  Ps5ImageInspectResult res{};
  res.image_size = src.size();
  if (out_icon_png)
    out_icon_png->clear();
  if (depth > 3) {
    res.error = "Nested container depth exceeded";
    return res;
  }
  res.format = detect_from_source(src);
  if (res.format == Ps5ImageFormat::Exfat) {
    ExfatReader rd(src);
    if (!rd.init(res.error))
      return res;
    const ExfatEntry *pe = rd.find_icase("sce_sys/param.json");
    bool is_json = true;
    if (!pe) {
      pe = rd.find_icase("sce_sys/param.sfo");
      is_json = false;
    }
    if (!pe) {
      res.error = "No sce_sys/param.json in exFAT image";
      return res;
    }
    std::vector<uint8_t> buf;
    if (!rd.read_file_bytes(*pe, 512u * 1024u, buf, res.error))
      return res;
    res.meta = is_json ? parse_param_json_bytes(buf.data(), buf.size())
                       : parse_sfo_bytes(buf.data(), buf.size());
    if (const ExfatEntry *ie = rd.find_icase("sce_sys/icon0.png")) {
      res.has_icon = true;
      if (out_icon_png)
        (void)rd.read_file_bytes(*ie, 4u * 1024u * 1024u, *out_icon_png,
                                 res.error);
    }
    res.ok = res.meta.valid;
    if (!res.ok)
      res.error = "Invalid param.json in exFAT image";
    return res;
  }
  if (res.format == Ps5ImageFormat::Ufs2) {
    Ufs2Reader rd(src);
    if (!rd.init(res.error))
      return res;
    const Ufs2Entry *pe = rd.find_icase("sce_sys/param.json");
    bool is_json = true;
    if (!pe) {
      pe = rd.find_icase("sce_sys/param.sfo");
      is_json = false;
    }
    if (pe) {
      std::vector<uint8_t> buf;
      if (!rd.read_file_bytes(*pe, 512u * 1024u, buf, res.error))
        return res;
      res.meta = is_json ? parse_param_json_bytes(buf.data(), buf.size())
                         : parse_sfo_bytes(buf.data(), buf.size());
      if (const Ufs2Entry *ie = rd.find_icase("sce_sys/icon0.png")) {
        res.has_icon = true;
        if (out_icon_png)
          (void)rd.read_file_bytes(*ie, 4u * 1024u * 1024u, *out_icon_png,
                                   res.error);
      }
      res.ok = res.meta.valid;
      return res;
    }
    // Check if UFS2 wraps an inner .exfat / .ffpfsc image using zero-temp streaming
    for (const auto &e : rd.entries()) {
      if (!e.is_dir && (ends_with_icase(e.path, ".exfat") ||
                        ends_with_icase(e.path, ".ffpfsc"))) {
        std::vector<int64_t> frags;
        if (!rd.collect_inode_frags(e.ino, e.size, frags, res.error))
          return res;
        struct Ufs2EntrySource final : public ByteSource {
          Ufs2Reader &rd_;
          std::vector<int64_t> frags_;
          uint64_t sz_;
          Ufs2EntrySource(Ufs2Reader &r, std::vector<int64_t> f, uint64_t s)
              : rd_(r), frags_(std::move(f)), sz_(s) {}
          uint64_t size() const override { return sz_; }
          bool read(uint64_t off, uint8_t *dst, size_t len) override {
            return rd_.read_range(frags_, sz_, off, dst, len);
          }
        } inner(rd, std::move(frags), e.size);
        res = inspect_source(inner, depth + 1, out_icon_png);
        res.format = Ps5ImageFormat::Ufs2;
        res.image_size = src.size();
        return res;
      }
    }
    res.error = "No sce_sys/param.json in UFS2 image";
    return res;
  }
  if (res.format == Ps5ImageFormat::Pfs) {
    PfscStream pfsc;
    std::string pfsc_err;
    if (open_ffpfsc_payload(src, pfsc, pfsc_err)) {
      PfscByteSource inner(std::move(pfsc));
      auto sub = inspect_source(inner, depth + 1, out_icon_png);
      sub.format = Ps5ImageFormat::Pfs;
      sub.image_size = src.size();
      return sub;
    }
    UnsignedPfsReader pfs(src);
    if (!pfs.init(res.error))
      return res;
    if (!pfs.find_icase("sce_sys/param.json")) {
      for (const auto &e : pfs.entries()) {
        if (!e.is_dir && e.size >= 16) {
          uint8_t head[16]{};
          if (pfs.read_inode_range(e.ino, e.size, 0, head, 16) &&
              (ends_with_icase(e.path, ".exfat") ||
               ends_with_icase(e.path, ".ffpfsc") ||
               rd_le64(head + 8) == 20130315ULL)) {
            PfsChildSource inner(&pfs, e.ino, e.size);
            auto sub = inspect_source(inner, depth + 1, out_icon_png);
            sub.format = Ps5ImageFormat::Pfs;
            sub.image_size = src.size();
            return sub;
          }
        }
      }
    }
    const PfsEntry *pe = pfs.find_icase("sce_sys/param.json");
    bool is_json = true;
    if (!pe) {
      pe = pfs.find_icase("sce_sys/param.sfo");
      is_json = false;
    }
    if (pe && !pe->is_dir && pe->size <= 4 * 1024 * 1024) {
      std::vector<uint8_t> pj(static_cast<size_t>(pe->size));
      if (pfs.read_inode_range(pe->ino, pe->size, 0, pj.data(), pj.size())) {
        res.meta = is_json ? parse_param_json_bytes(pj.data(), pj.size())
                           : parse_sfo_bytes(pj.data(), pj.size());
        res.ok = res.meta.valid;
      }
    }
    if (const auto *ie = pfs.find_icase("sce_sys/icon0.png");
        ie && !ie->is_dir && ie->size <= 8 * 1024 * 1024) {
      res.has_icon = true;
      if (out_icon_png) {
        out_icon_png->resize(static_cast<size_t>(ie->size));
        if (!pfs.read_inode_range(ie->ino, ie->size, 0, out_icon_png->data(),
                                  out_icon_png->size())) {
          out_icon_png->clear();
        }
      }
    }
    if (!res.ok && res.error.empty())
      res.error = "No sce_sys/param.json in PFS image";
    return res;
  }
  res.error = "Unrecognized PS5 image format";
  return res;
}

bool extract_source(ByteSource &src, const std::string &dest_dir,
                    const Ps5ImageProgressCb &progress,
                    std::atomic<bool> &cancel, int depth, std::string &err) {
  if (depth > 3) {
    err = "Nested container depth exceeded";
    return false;
  }
  const Ps5ImageFormat fmt = detect_from_source(src);
  if (fmt == Ps5ImageFormat::Exfat) {
    ExfatReader rd(src);
    return rd.init(err) && rd.extract_to_dir(dest_dir, progress, cancel, err);
  }
  if (fmt == Ps5ImageFormat::Ufs2) {
    Ufs2Reader rd(src);
    if (!rd.init(err))
      return false;
    // If UFS2 wraps a single .exfat/.ffpfsc image (no sce_sys/param.json), unwrap it.
    if (!rd.find_icase("sce_sys/param.json")) {
      for (const auto &e : rd.entries()) {
        if (!e.is_dir && (ends_with_icase(e.path, ".exfat") ||
                          ends_with_icase(e.path, ".ffpfsc"))) {
          const std::string tmp_img = dest_dir + "/.__inner.img";
          (void)ensure_dir_recursive(dest_dir);
          uint64_t dbytes = 0;
          if (!rd.extract_entry_to_file(e, tmp_img, progress, dbytes, e.size,
                                        cancel, err)) {
            (void)::unlink(tmp_img.c_str());
            return false;
          }
          const int tfd = ::open(tmp_img.c_str(), O_RDONLY);
          struct stat tst {};
          bool ok = false;
          if (tfd >= 0 && ::fstat(tfd, &tst) == 0) {
            FdSource inner_src(tfd, static_cast<uint64_t>(tst.st_size));
            ok = extract_source(inner_src, dest_dir, progress, cancel,
                                depth + 1, err);
          }
          if (tfd >= 0)
            ::close(tfd);
          (void)::unlink(tmp_img.c_str());
          return ok;
        }
      }
    }
    return rd.extract_to_dir(dest_dir, progress, cancel, err);
  }
  if (fmt == Ps5ImageFormat::Pfs) {
    PfscStream pfsc;
    std::string pfsc_err;
    if (open_ffpfsc_payload(src, pfsc, pfsc_err)) {
      const std::string tmp_img = dest_dir + "/.__pfsc_decoded.img";
      (void)ensure_dir_recursive(dest_dir);
      if (!pfsc.decode_to_file(tmp_img, progress, cancel, err)) {
        (void)::unlink(tmp_img.c_str());
        return false;
      }
      const int tfd = ::open(tmp_img.c_str(), O_RDONLY);
      struct stat tst {};
      bool ok = false;
      if (tfd >= 0 && ::fstat(tfd, &tst) == 0) {
        FdSource inner_src(tfd, static_cast<uint64_t>(tst.st_size));
        ok = extract_source(inner_src, dest_dir, progress, cancel, depth + 1,
                            err);
      }
      if (tfd >= 0)
        ::close(tfd);
      (void)::unlink(tmp_img.c_str());
      return ok;
    }
    UnsignedPfsReader pfs(src);
    if (!pfs.init(err))
      return false;
    return pfs.extract_to_dir(dest_dir, progress, cancel, err);
  }
  err = "Unrecognized PS5 image format";
  return false;
}

} // namespace

const char *ps5_image_format_name(Ps5ImageFormat fmt) {
  switch (fmt) {
  case Ps5ImageFormat::Exfat:
    return "exfat";
  case Ps5ImageFormat::Pfs:
    return "ffpfsc";
  case Ps5ImageFormat::Ufs2:
    return "ufs2";
  default:
    return "unknown";
  }
}

Ps5ImageFormat detect_ps5_image_format(const std::string &path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return Ps5ImageFormat::Unknown;
  struct stat st {};
  Ps5ImageFormat fmt = Ps5ImageFormat::Unknown;
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    FdSource src(fd, static_cast<uint64_t>(st.st_size));
    fmt = detect_from_source(src);
  }
  ::close(fd);
  return fmt;
}

Ps5ImageInspectResult inspect_ps5_image(const std::string &path) {
  Ps5ImageInspectResult res{};
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    res.error = "Cannot open image file";
    return res;
  }
  struct stat st {};
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    FdSource src(fd, static_cast<uint64_t>(st.st_size));
    res = inspect_source(src, 0, nullptr);
  } else {
    res.error = "Not a regular file";
  }
  ::close(fd);
  return res;
}

bool extract_ps5_image_icon_png(const std::string &path,
                                std::vector<uint8_t> &out_png) {
  out_png.clear();
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  bool ok = false;
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    FdSource src(fd, static_cast<uint64_t>(st.st_size));
    const auto res = inspect_source(src, 0, &out_png);
    ok = res.ok && !out_png.empty();
  }
  ::close(fd);
  return ok;
}

bool extract_ps5_image_to_dir(const std::string &image_path,
                              const std::string &dest_dir,
                              const Ps5ImageProgressCb &progress,
                              std::atomic<bool> &cancel, std::string &err_out) {
  const int fd = ::open(image_path.c_str(), O_RDONLY);
  if (fd < 0) {
    err_out = "Cannot open image file";
    return false;
  }
  struct stat st {};
  bool ok = false;
  if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
    FdSource src(fd, static_cast<uint64_t>(st.st_size));
    ok = extract_source(src, dest_dir, progress, cancel, 0, err_out);
  } else {
    err_out = "Not a regular file";
  }
  ::close(fd);
  return ok;
}

std::unique_ptr<Ps5ImageSession> open_ps5_image_session(const std::string &path,
                                                        std::string &err_out) {
  struct SessionImpl final : public Ps5ImageSession {
    int fd = -1;
    // Destroy items & owned_sources before readers (reverse declaration order).
    std::vector<std::unique_ptr<ExfatReader>> owned_exfat;
    std::vector<std::unique_ptr<Ufs2Reader>> owned_ufs2;
    std::vector<std::unique_ptr<UnsignedPfsReader>> owned_pfs;
    std::vector<std::unique_ptr<ByteSource>> owned_sources;
    std::vector<Ps5ImageStreamEntry> items;
    ~SessionImpl() override {
      items.clear();
      owned_sources.clear();
      owned_exfat.clear();
      owned_ufs2.clear();
      owned_pfs.clear();
      if (fd >= 0)
        ::close(fd);
    }
    const std::vector<Ps5ImageStreamEntry> &entries() const override {
      return items;
    }
  };

  struct Ufs2ChildSource final : public ByteSource {
    Ufs2Reader *rd;
    std::vector<int64_t> frags;
    uint64_t sz;
    Ufs2ChildSource(Ufs2Reader *r, std::vector<int64_t> f, uint64_t s)
        : rd(r), frags(std::move(f)), sz(s) {}
    uint64_t size() const override { return sz; }
    bool read(uint64_t off, uint8_t *dst, size_t len) override {
      return rd->read_range(frags, sz, off, dst, len);
    }
  };
  class SubRangeSource final : public ByteSource {
  public:
    SubRangeSource(ByteSource *p, uint64_t base, uint64_t sz)
        : parent(p), base_off(base), total_sz(sz) {}
    uint64_t size() const override { return total_sz; }
    bool read(uint64_t off, uint8_t *dst, size_t len) override {
      if (off > total_sz || len > total_sz - off)
        return false;
      return parent->read(base_off + off, dst, len);
    }
    ByteSource *parent;
    uint64_t base_off;
    uint64_t total_sz;
  };

  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    err_out = "Cannot open image file";
    return nullptr;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    err_out = "Not a regular file";
    return nullptr;
  }
  auto sess = std::make_unique<SessionImpl>();
  sess->fd = fd;
  auto root_src =
      std::make_unique<FdSource>(fd, static_cast<uint64_t>(st.st_size));
  ByteSource *cur = root_src.get();
  sess->owned_sources.push_back(std::move(root_src));

  for (int depth = 0; depth < 4; ++depth) {
    const Ps5ImageFormat fmt = detect_from_source(*cur);
    if (fmt == Ps5ImageFormat::Unknown && depth == 0) {
      const PkgContainerInfo pkg = inspect_pkg_container(path);
      if (pkg.valid) {
        uint64_t pfs_off = 0, pfs_sz = 0;
        for (const auto &pe : pkg.entries) {
          if (pe.id == 0x2000u || pe.name == "sce_sys/param.json" ||
              pe.name == "param.json") {
            const uint64_t po = pe.offset;
            const uint64_t ps = pe.size;
            sess->items.push_back(
                {"sce_sys/param.json", ps, false,
                 [fd, po, ps](uint64_t off, uint8_t *dst, size_t len) {
                   if (off > ps || len > ps - off)
                     return false;
                   return read_exact_fd(fd, po + off, dst, len);
                 }});
          } else if (pe.id == 0x0400u || pe.name == "pfs_image.dat") {
            pfs_off = pe.offset;
            pfs_sz = pe.size;
          }
        }
        // PS5 \x7FFIH FPKGs place the outer PFS superblock at 0x2000 (not in cnt entries).
        if (pfs_sz == 0 && cur->size() > 0x12000ULL) {
          uint8_t fih_hdr[16]{};
          uint8_t pfs_hdr[16]{};
          if (cur->read(0, fih_hdr, 16) && rd_le32(fih_hdr) == 0x4849467Fu &&
              cur->read(0x2000ULL, pfs_hdr, 16) &&
              rd_le64(pfs_hdr + 8) == 20130315ULL) {
            pfs_off = 0x2000ULL;
            pfs_sz = cur->size() - 0x2000ULL;
          }
        }
        if (pfs_sz > 0) {
          auto next_src =
              std::make_unique<SubRangeSource>(cur, pfs_off, pfs_sz);
          cur = next_src.get();
          sess->owned_sources.push_back(std::move(next_src));
          continue;
        }
        // PS5 \x7FFIH FPKG: AES-128-XTS outer PFS (zero passcode) at cnt+0x410.
        uint8_t fih_hdr[0x60]{};
        if (cur->read(0, fih_hdr, sizeof(fih_hdr)) &&
            rd_le32(fih_hdr) == 0x4849467Fu) {
          const uint64_t cnt_off = rd_le64(fih_hdr + 0x58);
          std::vector<uint8_t> cnt(0x4C0);
          if (cnt_off + cnt.size() <= cur->size() &&
              cur->read(cnt_off, cnt.data(), cnt.size()) &&
              rd_le32(cnt.data()) == 0x544E437Fu) {
            const uint64_t op_off = rd_be64(cnt.data() + 0x410);
            const uint64_t op_sz = rd_be64(cnt.data() + 0x418);
            std::string cid = pkg.content_id;
            if (cid.empty()) {
              const char *cp = reinterpret_cast<const char *>(cnt.data() + 0x40);
              size_t cl = 0;
              while (cl < 36 && cp[cl] != '\0')
                ++cl;
              cid.assign(cp, cl);
            }
            if (op_off > 0 && op_sz >= 0x20000ULL &&
                op_off + op_sz <= cur->size() &&
                std::memcmp(cnt.data() + 0x4A0, "PPRPLAIN-NOAUTH!", 16) == 0) {
              auto plain_src =
                  std::make_unique<SubRangeSource>(cur, op_off, op_sz);
              if (detect_from_source(*plain_src) != Ps5ImageFormat::Unknown) {
                cur = plain_src.get();
                sess->owned_sources.push_back(std::move(plain_src));
                continue;
              }
            }
            if (!cid.empty() && op_off > 0 && op_sz >= 0x20000ULL &&
                op_off + op_sz <= cur->size()) {
              class DecryptFpkgPfsSource final : public ByteSource {
              public:
                DecryptFpkgPfsSource(ByteSource *p, uint64_t base, uint64_t sz,
                                     const std::string &c, const uint8_t seed[16])
                    : parent(p), base_off(base), total_sz(sz) {
                  const auto ek = compute_pkg_key(
                      c, "00000000000000000000000000000000", 1);
                  uint8_t tk[16]{}, dk[16]{};
                  pfs_gen_enc_key(ek.data(), seed, true, tk, dk);
                  xts = std::make_unique<Aes128Xts>(dk, tk);
                }
                uint64_t size() const override { return total_sz; }
                bool read(uint64_t off, uint8_t *dst, size_t len) override {
                  if (off > total_sz || len > total_sz - off)
                    return false;
                  static constexpr uint64_t kBlk = 0x10000ULL;
                  std::vector<uint8_t> blk(kBlk);
                  size_t done = 0;
                  while (done < len) {
                    const uint64_t pos = off + done;
                    const uint64_t bidx = pos / kBlk;
                    const size_t boff = static_cast<size_t>(pos % kBlk);
                    const size_t take =
                        std::min<size_t>(len - done, kBlk - boff);
                    if (!parent->read(base_off + bidx * kBlk, blk.data(), kBlk))
                      return false;
                    xts->decrypt_unit(blk.data(), kBlk, bidx);
                    std::memcpy(dst + done, blk.data() + boff, take);
                    done += take;
                  }
                  return true;
                }
                ByteSource *parent;
                uint64_t base_off;
                uint64_t total_sz;
                std::unique_ptr<Aes128Xts> xts;
              };
              auto dec_src = std::make_unique<DecryptFpkgPfsSource>(
                  cur, op_off, op_sz, cid, cnt.data() + 0x4A0);
              if (detect_from_source(*dec_src) != Ps5ImageFormat::Unknown) {
                cur = dec_src.get();
                sess->owned_sources.push_back(std::move(dec_src));
                continue;
              }
            }
          }
        }
      }
    }
    if (fmt == Ps5ImageFormat::Exfat) {
      auto ex = std::make_unique<ExfatReader>(*cur);
      if (!ex->init(err_out))
        return nullptr;
      ExfatReader *ex_ptr = ex.get();
      sess->owned_exfat.push_back(std::move(ex));
      for (const auto &e : ex_ptr->entries()) {
        if (e.is_dir) {
          sess->items.push_back({e.path, 0, true, {}});
          continue;
        }
        struct LazyExfatState {
          ExfatEntry entry;
          std::vector<uint32_t> clusters;
          bool resolved = false;
        };
        auto st_ptr = std::make_shared<LazyExfatState>();
        st_ptr->entry = e;
        sess->items.push_back(
            {e.path, e.size, false,
             [ex_ptr, st_ptr](uint64_t off, uint8_t *dst, size_t len) {
               if (!st_ptr->resolved) {
                 std::string rerr;
                 if (!ex_ptr->resolve_clusters(st_ptr->entry, st_ptr->clusters,
                                               rerr))
                   return false;
                 st_ptr->resolved = true;
               }
               return ex_ptr->read_range(st_ptr->clusters, st_ptr->entry.size,
                                         st_ptr->entry.valid_size, off, dst,
                                         len);
             }});
      }
      return sess;
    }
    if (fmt == Ps5ImageFormat::Pfs) {
      PfscStream pfsc;
      std::string pfsc_err;
      if (open_ffpfsc_payload(*cur, pfsc, pfsc_err)) {
        auto next_src = std::make_unique<PfscByteSource>(std::move(pfsc));
        cur = next_src.get();
        sess->owned_sources.push_back(std::move(next_src));
        continue;
      }
      auto pfs = std::make_unique<UnsignedPfsReader>(*cur);
      if (!pfs->init(err_out))
        return nullptr;
      if (!pfs->find_icase("sce_sys/param.json")) {
        const PfsEntry *wrapped = nullptr;
        for (const auto &e : pfs->entries()) {
          if (!e.is_dir && e.size >= 16) {
            uint8_t head[16]{};
            if (pfs->read_inode_range(e.ino, e.size, 0, head, 16) &&
                (ends_with_icase(e.path, ".exfat") ||
                 ends_with_icase(e.path, ".ffpfsc") ||
                 ends_with_icase(e.path, "pfs_image.dat") ||
                 rd_le64(head + 8) == 20130315ULL)) {
              wrapped = &e;
              break;
            }
          }
        }
        if (wrapped) {
          auto next_src = std::make_unique<PfsChildSource>(
              pfs.get(), wrapped->ino, wrapped->size);
          sess->owned_pfs.push_back(std::move(pfs));
          cur = next_src.get();
          sess->owned_sources.push_back(std::move(next_src));
          continue;
        }
      }
      UnsignedPfsReader *pfs_ptr = pfs.get();
      sess->owned_pfs.push_back(std::move(pfs));
      for (const auto &e : pfs_ptr->entries()) {
        if (e.is_dir) {
          sess->items.push_back({e.path, 0, true, {}});
          continue;
        }
        const uint32_t ino = e.ino;
        const uint64_t sz = e.size;
        sess->items.push_back(
            {e.path, sz, false,
             [pfs_ptr, ino, sz](uint64_t off, uint8_t *dst, size_t len) {
               return pfs_ptr->read_inode_range(ino, sz, off, dst, len);
             }});
      }
      return sess;
    }
    if (fmt == Ps5ImageFormat::Ufs2) {
      auto u2 = std::make_unique<Ufs2Reader>(*cur);
      if (!u2->init(err_out))
        return nullptr;
      if (!u2->find_icase("sce_sys/param.json")) {
        const Ufs2Entry *wrapped = nullptr;
        for (const auto &e : u2->entries()) {
          if (!e.is_dir && (ends_with_icase(e.path, ".exfat") ||
                            ends_with_icase(e.path, ".ffpfsc"))) {
            wrapped = &e;
            break;
          }
        }
        if (wrapped) {
          std::vector<int64_t> frags;
          if (!u2->collect_inode_frags(wrapped->ino, wrapped->size, frags,
                                       err_out))
            return nullptr;
          auto next_src = std::make_unique<Ufs2ChildSource>(
              u2.get(), std::move(frags), wrapped->size);
          sess->owned_ufs2.push_back(std::move(u2));
          cur = next_src.get();
          sess->owned_sources.push_back(std::move(next_src));
          continue;
        }
      }
      Ufs2Reader *u2_ptr = u2.get();
      sess->owned_ufs2.push_back(std::move(u2));
      for (const auto &e : u2_ptr->entries()) {
        if (e.is_dir) {
          sess->items.push_back({e.path, 0, true, {}});
          continue;
        }
        struct LazyUfs2State {
          uint32_t ino = 0;
          uint64_t size = 0;
          std::vector<int64_t> frags;
          bool resolved = false;
        };
        auto st_ptr = std::make_shared<LazyUfs2State>();
        st_ptr->ino = e.ino;
        st_ptr->size = e.size;
        sess->items.push_back(
            {e.path, e.size, false,
             [u2_ptr, st_ptr](uint64_t off, uint8_t *dst, size_t len) {
               if (!st_ptr->resolved) {
                 std::string rerr;
                 if (!u2_ptr->collect_inode_frags(st_ptr->ino, st_ptr->size,
                                                  st_ptr->frags, rerr))
                   return false;
                 st_ptr->resolved = true;
               }
               return u2_ptr->read_range(st_ptr->frags, st_ptr->size, off, dst,
                                         len);
             }});
      }
      return sess;
    }
    err_out = "Unrecognized PS5 image format";
    return nullptr;
  }
  err_out = "Nested container depth exceeded";
  return nullptr;
}

} // namespace max::daemon::ps5_pkg
