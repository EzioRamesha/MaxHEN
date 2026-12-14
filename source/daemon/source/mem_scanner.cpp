#include "mem_scanner.hpp"

#include "aob_pattern.hpp"

#include <max/fs.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::mem_scan {
namespace {

constexpr size_t kMaxCandidates = 65536;
constexpr size_t kMaxDisplayHits = 200;
constexpr size_t kChunkBytes = 64 * 1024;
constexpr size_t kMaxSectionScan = 64 * 1024 * 1024;

size_t type_size(ValueType t) {
  switch (t) {
  case ValueType::U8:
    return 1;
  case ValueType::U16:
    return 2;
  case ValueType::U32:
  case ValueType::F32:
    return 4;
  case ValueType::U64:
  case ValueType::F64:
    return 8;
  }
  return 4;
}

bool encode_value(ValueType t, const std::string &s, uint8_t raw[8],
                  uint64_t &bits_out) {
  std::memset(raw, 0, 8);
  bits_out = 0;
  if (s.empty())
    return false;
  char *end = nullptr;
  errno = 0;
  switch (t) {
  case ValueType::U8: {
    unsigned long v = std::strtoul(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE || v > 0xFFul)
      return false;
    uint8_t x = static_cast<uint8_t>(v);
    std::memcpy(raw, &x, 1);
    bits_out = x;
    return true;
  }
  case ValueType::U16: {
    unsigned long v = std::strtoul(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE || v > 0xFFFFul)
      return false;
    uint16_t x = static_cast<uint16_t>(v);
    std::memcpy(raw, &x, 2);
    bits_out = x;
    return true;
  }
  case ValueType::U32: {
    unsigned long long v = std::strtoull(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE ||
        v > 0xFFFFFFFFull)
      return false;
    uint32_t x = static_cast<uint32_t>(v);
    std::memcpy(raw, &x, 4);
    bits_out = x;
    return true;
  }
  case ValueType::U64: {
    unsigned long long v = std::strtoull(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE)
      return false;
    uint64_t x = static_cast<uint64_t>(v);
    std::memcpy(raw, &x, 8);
    bits_out = x;
    return true;
  }
  case ValueType::F32: {
    float x = std::strtof(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE)
      return false;
    std::memcpy(raw, &x, 4);
    uint32_t b = 0;
    std::memcpy(&b, &x, 4);
    bits_out = b;
    return true;
  }
  case ValueType::F64: {
    double x = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE)
      return false;
    std::memcpy(raw, &x, 8);
    std::memcpy(&bits_out, &x, 8);
    return true;
  }
  }
  return false;
}

uint64_t read_bits(const uint8_t *p, ValueType t) {
  uint64_t b = 0;
  std::memcpy(&b, p, type_size(t));
  return b;
}

std::string format_bits(uint64_t bits, ValueType t) {
  char buf[64]{};
  switch (t) {
  case ValueType::U8:
    std::snprintf(buf, sizeof(buf), "%u", static_cast<unsigned>(bits & 0xFFu));
    break;
  case ValueType::U16:
    std::snprintf(buf, sizeof(buf), "%u",
                  static_cast<unsigned>(bits & 0xFFFFu));
    break;
  case ValueType::U32:
    std::snprintf(buf, sizeof(buf), "%u",
                  static_cast<unsigned>(bits & 0xFFFFFFFFu));
    break;
  case ValueType::U64:
    std::snprintf(buf, sizeof(buf), "%llu",
                  static_cast<unsigned long long>(bits));
    break;
  case ValueType::F32: {
    float f = 0.0f;
    uint32_t b32 = static_cast<uint32_t>(bits);
    std::memcpy(&f, &b32, 4);
    std::snprintf(buf, sizeof(buf), "%.4g", static_cast<double>(f));
    break;
  }
  case ValueType::F64: {
    double d = 0.0;
    std::memcpy(&d, &bits, 8);
    std::snprintf(buf, sizeof(buf), "%.6g", d);
    break;
  }
  }
  return buf;
}

bool match_cmp(uint64_t cur, uint64_t prev, uint64_t target, ValueType t,
               NextCmp cmp) {
  switch (cmp) {
  case NextCmp::Exact:
    if (t == ValueType::F32) {
      float a = 0.0f, b = 0.0f;
      uint32_t ca = static_cast<uint32_t>(cur),
               tb = static_cast<uint32_t>(target);
      std::memcpy(&a, &ca, 4);
      std::memcpy(&b, &tb, 4);
      return std::fabs(a - b) < 1e-4f;
    }
    if (t == ValueType::F64) {
      double a = 0.0, b = 0.0;
      std::memcpy(&a, &cur, 8);
      std::memcpy(&b, &target, 8);
      return std::fabs(a - b) < 1e-6;
    }
    return cur == target;
  case NextCmp::Changed:
    return cur != prev;
  case NextCmp::Unchanged:
    return cur == prev;
  case NextCmp::Increased:
    if (t == ValueType::F32) {
      float a = 0.0f, b = 0.0f;
      uint32_t ca = static_cast<uint32_t>(cur),
               pb = static_cast<uint32_t>(prev);
      std::memcpy(&a, &ca, 4);
      std::memcpy(&b, &pb, 4);
      return a > b;
    }
    if (t == ValueType::F64) {
      double a = 0.0, b = 0.0;
      std::memcpy(&a, &cur, 8);
      std::memcpy(&b, &prev, 8);
      return a > b;
    }
    return cur > prev;
  case NextCmp::Decreased:
    if (t == ValueType::F32) {
      float a = 0.0f, b = 0.0f;
      uint32_t ca = static_cast<uint32_t>(cur),
               pb = static_cast<uint32_t>(prev);
      std::memcpy(&a, &ca, 4);
      std::memcpy(&b, &pb, 4);
      return a < b;
    }
    if (t == ValueType::F64) {
      double a = 0.0, b = 0.0;
      std::memcpy(&a, &cur, 8);
      std::memcpy(&b, &prev, 8);
      return a < b;
    }
    return cur < prev;
  }
  return false;
}

std::string format_hex_bytes(const uint8_t *buf, size_t len) {
  std::string out;
  out.reserve(len * 3);
  char b[4]{};
  for (size_t i = 0; i < len; ++i) {
    if (i > 0)
      out.push_back(' ');
    std::snprintf(b, sizeof(b), "%02X", buf[i]);
    out += b;
  }
  return out;
}

} // namespace

bool parse_value_type(const std::string &s, ValueType &out) {
  if (s == "u8") { out = ValueType::U8; return true; }
  if (s == "u16") { out = ValueType::U16; return true; }
  if (s == "u32") { out = ValueType::U32; return true; }
  if (s == "u64") { out = ValueType::U64; return true; }
  if (s == "f32") { out = ValueType::F32; return true; }
  if (s == "f64") { out = ValueType::F64; return true; }
  return false;
}

const char *value_type_name(ValueType t) {
  switch (t) {
  case ValueType::U8: return "u8";
  case ValueType::U16: return "u16";
  case ValueType::U32: return "u32";
  case ValueType::U64: return "u64";
  case ValueType::F32: return "f32";
  case ValueType::F64: return "f64";
  }
  return "u32";
}

bool parse_next_cmp(const std::string &s, NextCmp &out) {
  if (s == "exact") { out = NextCmp::Exact; return true; }
  if (s == "changed") { out = NextCmp::Changed; return true; }
  if (s == "unchanged") { out = NextCmp::Unchanged; return true; }
  if (s == "increased") { out = NextCmp::Increased; return true; }
  if (s == "decreased") { out = NextCmp::Decreased; return true; }
  return false;
}

MemScanner::MemScanner(ProcessMemory &mem, std::string cheats_dir)
    : mem_(mem), cheats_dir_(std::move(cheats_dir)) {}

bool MemScanner::initial_scan(pid_t pid, ValueType type,
                              const std::string &val_str,
                              std::vector<ScanHit> &out_hits,
                              size_t &out_total, uint64_t &out_base,
                              std::string &err) {
  uint8_t target_raw[8]{};
  uint64_t target_bits = 0;
  if (!encode_value(type, val_str, target_raw, target_bits)) {
    err = "Invalid target value";
    return false;
  }

  ProcessEbootInfo eboot;
  if (!mem_.find_eboot(pid, eboot) || eboot.image_base == 0) {
    err = "Could not inspect running game eboot";
    return false;
  }

  const size_t vsize = type_size(type);
  const size_t align = vsize <= 4 ? vsize : 4;
  std::vector<uint8_t> chunk(kChunkBytes);
  std::vector<Candidate> found;

  for (const auto &sec : eboot.sections) {
    if (!sec.is_data || sec.length < vsize)
      continue;
    const size_t scan_len = std::min(sec.length, kMaxSectionScan);
    for (size_t off = 0; off < scan_len; off += kChunkBytes) {
      const size_t to_read = std::min(kChunkBytes, scan_len - off);
      if (to_read < vsize)
        break;
      if (!mem_.read(pid, sec.start + off, chunk.data(), to_read))
        continue;
      for (size_t i = 0; i + vsize <= to_read; i += align) {
        const uint64_t cur = read_bits(chunk.data() + i, type);
        if (match_cmp(cur, cur, target_bits, type, NextCmp::Exact)) {
          if (found.size() < kMaxCandidates)
            found.push_back({sec.start + off + i, cur});
        }
      }
      if (found.size() >= kMaxCandidates)
        break;
    }
    if (found.size() >= kMaxCandidates)
      break;
  }

  std::lock_guard<std::mutex> lock(scan_mu_);
  scan_pid_ = pid;
  scan_base_ = eboot.image_base;
  scan_type_ = type;
  candidates_ = std::move(found);
  out_total = candidates_.size();
  out_base = scan_base_;
  out_hits.clear();
  const size_t n = std::min(candidates_.size(), kMaxDisplayHits);
  out_hits.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const uint64_t addr = candidates_[i].addr;
    const uint64_t off =
        (scan_base_ != 0 && addr >= scan_base_) ? (addr - scan_base_) : addr;
    out_hits.push_back({addr, off, format_bits(candidates_[i].prev_bits, type)});
  }
  return true;
}

bool MemScanner::next_scan(pid_t pid, NextCmp cmp, const std::string &val_str,
                           std::vector<ScanHit> &out_hits, size_t &out_total,
                           uint64_t &out_base, std::string &err) {
  std::lock_guard<std::mutex> lock(scan_mu_);
  if (scan_pid_ != pid || candidates_.empty()) {
    err = "No active scan for this game; run Initial Scan first";
    return false;
  }

  uint8_t target_raw[8]{};
  uint64_t target_bits = 0;
  if (cmp == NextCmp::Exact &&
      !encode_value(scan_type_, val_str, target_raw, target_bits)) {
    err = "Invalid target value";
    return false;
  }

  const size_t vsize = type_size(scan_type_);
  std::vector<Candidate> next;
  next.reserve(candidates_.size() / 4 + 1);
  for (const auto &c : candidates_) {
    uint8_t buf[8]{};
    if (!mem_.read(pid, c.addr, buf, vsize))
      continue;
    const uint64_t cur = read_bits(buf, scan_type_);
    if (match_cmp(cur, c.prev_bits, target_bits, scan_type_, cmp)) {
      next.push_back({c.addr, cur});
    }
  }

  candidates_ = std::move(next);
  out_total = candidates_.size();
  out_base = scan_base_;
  out_hits.clear();
  const size_t n = std::min(candidates_.size(), kMaxDisplayHits);
  out_hits.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    const uint64_t addr = candidates_[i].addr;
    const uint64_t off =
        (scan_base_ != 0 && addr >= scan_base_) ? (addr - scan_base_) : addr;
    out_hits.push_back(
        {addr, off, format_bits(candidates_[i].prev_bits, scan_type_)});
  }
  return true;
}

bool MemScanner::write_value(pid_t pid, uint64_t addr, ValueType type,
                             const std::string &val_str, std::string &err) {
  uint8_t raw[8]{};
  uint64_t bits = 0;
  if (!encode_value(type, val_str, raw, bits)) {
    err = "Invalid value";
    return false;
  }
  if (!mem_.write(pid, addr, raw, type_size(type))) {
    err = "Memory write failed";
    return false;
  }
  return true;
}

bool MemScanner::set_freeze(pid_t pid, uint64_t addr, ValueType type,
                            const std::string &val_str, bool enable) {
  std::lock_guard<std::mutex> lock(freeze_mu_);
  freezes_.erase(std::remove_if(freezes_.begin(), freezes_.end(),
                                [&](const FreezeEntry &e) {
                                  return e.addr == addr;
                                }),
                 freezes_.end());
  if (!enable)
    return false;
  uint8_t raw[8]{};
  uint64_t bits = 0;
  if (!encode_value(type, val_str, raw, bits))
    return false;
  FreezeEntry fe{};
  fe.pid = pid;
  fe.addr = addr;
  fe.type = type;
  std::memcpy(fe.raw, raw, 8);
  fe.size = type_size(type);
  fe.value_str = val_str;
  freezes_.push_back(std::move(fe));
  return true;
}

std::vector<FreezeEntry> MemScanner::list_freezes() const {
  std::lock_guard<std::mutex> lock(freeze_mu_);
  return freezes_;
}

void MemScanner::clear_freezes() {
  std::lock_guard<std::mutex> lock(freeze_mu_);
  freezes_.clear();
}

bool MemScanner::tick_freezes() {
  std::vector<FreezeEntry> snap;
  {
    std::lock_guard<std::mutex> lock(freeze_mu_);
    if (freezes_.empty())
      return false;
    snap = freezes_;
  }
  std::vector<pid_t> dead_pids;
  for (const auto &fe : snap) {
    if (fe.pid > 1 && fe.addr != 0) {
      if (!mem_.write(fe.pid, fe.addr, fe.raw, fe.size)) {
        if (!mem_.is_process_alive(fe.pid))
          dead_pids.push_back(fe.pid);
      }
    }
  }
  if (!dead_pids.empty()) {
    std::lock_guard<std::mutex> lock(freeze_mu_);
    freezes_.erase(
        std::remove_if(freezes_.begin(), freezes_.end(),
                       [&](const FreezeEntry &e) {
                         return std::find(dead_pids.begin(), dead_pids.end(),
                                          e.pid) != dead_pids.end();
                       }),
        freezes_.end());
  }
  std::lock_guard<std::mutex> lock(freeze_mu_);
  return !freezes_.empty();
}

bool MemScanner::export_cheat_json(const std::string &title_id,
                                   const std::string &version,
                                   const std::string &cheat_name,
                                   uint64_t addr, ValueType type,
                                   const std::string &val_str,
                                   std::string &out_path,
                                   std::string &err) const {
  if (title_id.size() != 9) {
    err = "Invalid title_id";
    return false;
  }
  uint8_t raw[8]{};
  uint64_t bits = 0;
  if (!encode_value(type, val_str, raw, bits)) {
    err = "Invalid value";
    return false;
  }
  const size_t sz = type_size(type);
  char hex[32]{};
  for (size_t i = 0; i < sz; ++i)
    std::snprintf(hex + i * 2, 3, "%02X", raw[i]);

  uint64_t offset = addr;
  {
    std::lock_guard<std::mutex> lock(scan_mu_);
    if (scan_base_ != 0 && addr >= scan_base_)
      offset = addr - scan_base_;
  }

  const std::string ver = version.empty() ? "01.00" : version;
  (void)::mkdir(cheats_dir_.c_str(), 0777);
  out_path = cheats_dir_ + "/" + title_id + "_" + ver + "_custom.json";

  char off_buf[32]{};
  std::snprintf(off_buf, sizeof(off_buf), "%llX",
                static_cast<unsigned long long>(offset));
  const std::string name = cheat_name.empty() ? "Custom Cheat" : cheat_name;
  const std::string json =
      std::string("{\"name\":\"") + title_id + "\",\"id\":\"" + title_id +
      "\",\"version\":\"" + ver +
      "\",\"process\":\"eboot.bin\",\"mods\":[{\"name\":\"" + name +
      "\",\"type\":\"checkbox\",\"memory\":[{\"offset\":\"" + off_buf +
      "\",\"on\":\"" + hex + "\",\"off\":\"" + hex + "\"}]}]}\n";

  if (!write_file_atomic(out_path.c_str(), json.data(), json.size())) {
    err = "Failed to write cheat file";
    return false;
  }
  return true;
}

bool MemScanner::aob_scan(pid_t pid, const std::string &pattern_str,
                          bool exec_only, std::vector<ScanHit> &out_hits,
                          size_t &out_total, uint64_t &out_base,
                          std::string &err) const {
  out_hits.clear();
  out_total = 0;
  out_base = 0;

  aob::CompiledAob pat;
  if (!aob::parse_pattern(pattern_str, pat) || pat.size() > 256) {
    err = "Invalid AOB pattern (use hex pairs and ?? wildcards)";
    return false;
  }

  ProcessEbootInfo eboot;
  if (!mem_.find_eboot(pid, eboot) || eboot.image_base == 0) {
    err = "Could not inspect running game eboot";
    return false;
  }
  out_base = eboot.image_base;

  const size_t plen = pat.size();
  const size_t overlap = plen > 1 ? plen - 1 : 0;
  std::vector<uint8_t> chunk(kChunkBytes + overlap);

  for (const auto &sec : eboot.sections) {
    if (exec_only ? !sec.is_text : (!sec.is_data && !sec.is_text))
      continue;
    if (sec.length < plen)
      continue;
    const size_t scan_len = std::min(sec.length, kMaxSectionScan);
    for (size_t off = 0; off < scan_len; off += kChunkBytes) {
      const size_t to_read =
          std::min(kChunkBytes + overlap, scan_len - off);
      if (to_read < plen)
        break;
      if (!mem_.read(pid, sec.start + off, chunk.data(), to_read))
        continue;
      std::vector<size_t> local_hits;
      aob::find_all(pat, chunk.data(), to_read, local_hits,
                    kMaxCandidates - out_total);
      for (size_t i : local_hits) {
        ++out_total;
        if (out_hits.size() < kMaxDisplayHits) {
          const uint64_t addr = sec.start + off + i;
          out_hits.push_back(
              {addr, addr >= out_base ? addr - out_base : 0,
               format_hex_bytes(chunk.data() + i, std::min<size_t>(plen, 16))});
        }
        if (out_total >= kMaxCandidates)
          return true;
      }
    }
  }
  return true;
}

bool MemScanner::adopt_cheat_json(pid_t pid, const std::string &title_id,
                                  const std::string &cheat_path,
                                  std::string &out_path, size_t &out_relocated,
                                  size_t &out_total_mods,
                                  std::string &err) const {
  out_relocated = 0;
  out_total_mods = 0;
  if (title_id.size() != 9) {
    err = "Invalid title_id";
    return false;
  }

  const int rfd = ::open(cheat_path.c_str(), O_RDONLY);
  if (rfd < 0) {
    err = "Cannot open cheat file";
    return false;
  }
  std::string content;
  char buf[4096];
  ssize_t nr = 0;
  while ((nr = ::read(rfd, buf, sizeof(buf))) > 0) {
    content.append(buf, static_cast<size_t>(nr));
    if (content.size() > 1024 * 1024)
      break;
  }
  ::close(rfd);
  if (content.empty()) {
    err = "Empty cheat file";
    return false;
  }

  std::string updated = content;
  size_t pos = 0;
  while ((pos = updated.find("\"offset\"", pos)) != std::string::npos) {
    const size_t obj_start = updated.rfind('{', pos);
    const size_t obj_end = updated.find('}', pos);
    if (obj_start == std::string::npos || obj_end == std::string::npos ||
        obj_end <= obj_start) {
      pos += 8;
      continue;
    }
    ++out_total_mods;
    const std::string obj = updated.substr(obj_start, obj_end - obj_start + 1);

    auto extract_str = [&](const char *key) -> std::string {
      const std::string needle = std::string("\"") + key + "\"";
      const size_t k = obj.find(needle);
      if (k == std::string::npos)
        return {};
      const size_t colon = obj.find(':', k + needle.size());
      if (colon == std::string::npos)
        return {};
      const size_t q1 = obj.find('"', colon + 1);
      if (q1 == std::string::npos)
        return {};
      const size_t q2 = obj.find('"', q1 + 1);
      if (q2 == std::string::npos)
        return {};
      return obj.substr(q1 + 1, q2 - q1 - 1);
    };

    std::string pat = extract_str("aob");
    if (pat.empty())
      pat = extract_str("pattern");
    if (pat.empty())
      pat = extract_str("sig");
    if (pat.empty()) {
      const std::string off_bytes = extract_str("off");
      if (off_bytes.size() >= 8)
        pat = off_bytes;
    }

    if (!pat.empty()) {
      std::vector<ScanHit> hits;
      size_t total = 0;
      uint64_t base = 0;
      std::string serr;
      if (aob_scan(pid, pat, true, hits, total, base, serr) && !hits.empty()) {
        char obuf[32]{};
        std::snprintf(obuf, sizeof(obuf), "%llX",
                      static_cast<unsigned long long>(hits[0].offset));
        const size_t ok_pos = updated.find("\"offset\"", obj_start);
        const size_t colon = updated.find(':', ok_pos + 8);
        const size_t q1 = updated.find('"', colon + 1);
        const size_t q2 = updated.find('"', q1 + 1);
        if (q1 != std::string::npos && q2 != std::string::npos &&
            q2 < obj_end) {
          const ptrdiff_t delta =
              static_cast<ptrdiff_t>(std::strlen(obuf)) -
              static_cast<ptrdiff_t>(q2 - q1 - 1);
          updated.replace(q1 + 1, q2 - q1 - 1, obuf);
          ++out_relocated;
          pos = static_cast<size_t>(static_cast<ptrdiff_t>(obj_end) + delta + 1);
          continue;
        }
      }
    }
    pos = obj_end + 1;
  }

  (void)::mkdir(cheats_dir_.c_str(), 0777);
  out_path = cheats_dir_ + "/" + title_id + "_adopted.json";
  if (!write_file_atomic(out_path.c_str(), updated.data(), updated.size())) {
    err = "Failed to save adopted cheat file";
    return false;
  }
  return true;
}

} // namespace max::daemon::mem_scan
