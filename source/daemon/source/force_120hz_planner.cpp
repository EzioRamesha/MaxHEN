#include "force_120hz_planner.hpp"

#include "aob_pattern.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace max::daemon::force_120hz {

namespace {

struct ShellCorePattern {
  const char *pattern;
  size_t offset;
  bool is_4arg;
};

constexpr ShellCorePattern kPs5ShellCorePatterns[] = {
    // 4.00 - 6.00 & 8.00
    {"e8 ? ? ? ? 48 8b 85 ? ? ? ? 4c 89 ? ? 89 ? 48 8b 70 10 e8 ? ? ? ?", 22,
     false},
    // 7.00
    {"49 8b 76 10 4c 89 ef 4c 89 e2 e8 ? ? ? ? 85 c0 0f 89", 10, false},
    // 9.00+ - 10.00+
    {"48 8b 85 ? ? ? ? 48 8d 75 ? 4c 89 ef 4c 89 ? 48 8b 50 10 e8 ? ? ? ? 41 "
     "89 ?",
     21, true},
    // 11.00+
    {"49 8b 55 10 48 8b bd ? ? ? ? 48 8d 75 ? 4c 89 e1 e8 ? ? ? ? 41 89 c6",
     18, true},
    // 12.00+
    {"49 8b 55 10 48 8b bd ? ? ? ? 48 8b 8d ? ? ? ? 48 8d 75 ? e8 ? ? ? ? 41 "
     "89 c6",
     22, true},
};

struct CompiledShellCorePattern {
  aob::CompiledAob pat;
  size_t hit_offset = 0;
  bool is_4arg = false;
};

} // namespace

uintptr_t Force120HzPlanner::page_align_down(uintptr_t va) {
  return va & ~kPageMask;
}

size_t Force120HzPlanner::page_span_bytes(uintptr_t start_va, size_t len) {
  if (len == 0)
    return 0;
  const uintptr_t aligned_start = page_align_down(start_va);
  const uintptr_t aligned_end =
      page_align_down(start_va + len - 1) + kPageSize;
  return static_cast<size_t>(aligned_end - aligned_start);
}

bool Force120HzPlanner::ranges_overlap(uintptr_t a_start, size_t a_len,
                                       uintptr_t b_start, size_t b_len) {
  if (a_len == 0 || b_len == 0)
    return false;
  const uintptr_t a_end = a_start + a_len;
  const uintptr_t b_end = b_start + b_len;
  return a_start < b_end && b_start < a_end;
}

bool Force120HzPlanner::is_nathan_drake_collection(std::string_view title_id) {
  static constexpr std::array<const char *, 8> kUccTitleIds = {
      "CUSA01399", "CUSA02320", "CUSA02343", "CUSA02344",
      "CUSA02826", "CUSA03280", "CUSA03281", "CUSA03282",
  };
  for (const char *id : kUccTitleIds) {
    if (title_id == id)
      return true;
  }
  return false;
}

uint32_t Force120HzPlanner::shellcore_attr3_offset_for_fw(uint32_t fw_major) {
  if (fw_major == 0)
    return 0;
  if (fw_major <= 0x1060u)
    return 0x26Cu + 8u;
  if (fw_major <= 0x1300u)
    return 0x1F4u + 8u;
  return 0x214u + 8u;
}

bool Force120HzPlanner::scan_shellcore_patterns(uintptr_t start, size_t size,
                                                uint32_t fw_major,
                                                uintptr_t &call_site_out,
                                                bool &is_4arg_out) const {
  call_site_out = 0;
  is_4arg_out = false;

  std::array<size_t, 5> order = {0, 1, 2, 3, 4};
  if (fw_major >= 0x1200u)
    order = {4, 3, 2, 0, 1};
  else if (fw_major >= 0x1100u)
    order = {3, 4, 2, 0, 1};
  else if (fw_major >= 0x900u)
    order = {2, 3, 4, 0, 1};
  else if (fw_major == 0x700u)
    order = {1, 0, 2, 3, 4};

  std::vector<CompiledShellCorePattern> compiled;
  compiled.reserve(order.size());
  size_t max_pat_len = 0;
  for (size_t idx : order) {
    CompiledShellCorePattern cp;
    if (!aob::parse_pattern(kPs5ShellCorePatterns[idx].pattern, cp.pat))
      continue;
    cp.hit_offset = kPs5ShellCorePatterns[idx].offset;
    cp.is_4arg = kPs5ShellCorePatterns[idx].is_4arg;
    max_pat_len = std::max(max_pat_len, cp.pat.size());
    compiled.push_back(std::move(cp));
  }
  if (compiled.empty() || size < max_pat_len)
    return false;

  const size_t overlap = max_pat_len > 1 ? max_pat_len - 1 : 0;
  std::vector<uint8_t> buf(kScanChunkBytes + overlap);

  size_t off = 0;
  size_t carry = 0;
  while (off < size) {
    const size_t to_read = std::min(kScanChunkBytes, size - off);
    size_t got = 0;
    size_t skip = 0;
    if (!mem_.read_contiguous(start + off, buf.data() + carry, to_read, got,
                              skip)) {
      carry = 0;
      off += skip > 0 ? skip : kPageSize;
      continue;
    }

    const size_t total = carry + got;
    const uintptr_t window_base = start + off - carry;
    for (const auto &cp : compiled) {
      const size_t pos = aob::find_first(cp.pat, buf.data(), total);
      if (pos != std::string::npos) {
        call_site_out = window_base + pos + cp.hit_offset;
        is_4arg_out = cp.is_4arg;
        return true;
      }
    }

    if (overlap > 0 && total >= overlap) {
      std::memmove(buf.data(), buf.data() + total - overlap, overlap);
      carry = overlap;
    } else {
      carry = 0;
    }
    off += got;
  }
  return false;
}

size_t Force120HzPlanner::scan_got_range(
    uintptr_t range_start, size_t range_len,
    const std::vector<GotSlotTarget> &targets, std::vector<uint8_t> &buf,
    bool stop_on_bss_hole, std::vector<GotSlotPatch> &slots_out) const {
  constexpr size_t kPtrSize = sizeof(uint64_t);
  if (range_start == 0 || range_len < kPtrSize)
    return 0;

  size_t found = 0;
  size_t off = 0;
  size_t unmapped_pages = 0;
  while (off + kPtrSize <= range_len) {
    const uintptr_t addr = range_start + off;
    const size_t to_read = std::min(buf.size(), range_len - off);
    size_t got = 0;
    size_t skip = 0;
    if (!mem_.read_contiguous(addr, buf.data(), to_read, got, skip)) {
      off += skip > 0 ? skip : kPageSize;
      ++unmapped_pages;
      if (stop_on_bss_hole && off >= 64u * 1024u && unmapped_pages >= 8u)
        break;
      continue;
    }
    unmapped_pages = 0;
    const size_t aligned_got =
        ((addr & (kPtrSize - 1)) == 0) ? (got & ~(kPtrSize - 1)) : got;
    const size_t step = ((addr & (kPtrSize - 1)) == 0) ? kPtrSize : 1;
    for (size_t i = 0; i + kPtrSize <= aligned_got; i += step) {
      uint64_t cur = 0;
      std::memcpy(&cur, buf.data() + i, sizeof(cur));
      for (const auto &t : targets) {
        if (cur == t.symbol_va) {
          slots_out.push_back({addr + i, t.hook_va});
          if (t.hits_out != nullptr)
            ++(*t.hits_out);
          ++found;
        }
      }
    }
    off += (aligned_got > 0) ? aligned_got : got;
  }
  return found;
}

ModuleSpace
Force120HzPlanner::make_module_space(const ModuleSpaceLayout &layout) const {
  return ModuleSpace(mem_, layout);
}

ModuleSpace::ModuleSpace(TargetPatchMemory &mem,
                         const ModuleSpaceLayout &layout)
    : mem_(mem) {
  // Allocate caves from the END of eh_frame and text_tail downward to avoid
  // colliding with ShadowMount+ / kstuff which allocate from the start.
  if (layout.eh_frame != 0 && layout.eh_frame_size >= 256u) {
    eh_base_ = (layout.eh_frame + 15u) & ~15ull;
    const uintptr_t eh_end = (layout.eh_frame + layout.eh_frame_size) & ~15ull;
    if (eh_end > eh_base_)
      eh_avail_ = static_cast<size_t>(eh_end - eh_base_);
    eh_cursor_ = eh_end;
  }
  if (layout.text_start != 0 && layout.text_length != 0) {
    const uintptr_t raw_end = layout.text_start + layout.text_length;
    const uintptr_t aligned_tail = (raw_end + 15u) & ~15ull;
    const uintptr_t page_end = ((raw_end + kPageMask) & ~kPageMask) & ~15ull;
    if (page_end > aligned_tail) {
      text_cursor_ = page_end;
      text_avail_ = static_cast<size_t>(page_end - aligned_tail);
    }
  }
}

uintptr_t ModuleSpace::allocate(size_t bytes) {
  const size_t aligned = (bytes + 15u) & ~15u;
  if (eh_avail_ >= aligned) {
    const uintptr_t addr = eh_cursor_ - aligned;
    if (mem_.is_mapped(addr, aligned)) {
      eh_cursor_ = addr;
      eh_avail_ -= aligned;
      mark_allocated_range(addr, aligned);
      return addr;
    }
    eh_avail_ = 0;
  }
  if (text_avail_ >= aligned) {
    const uintptr_t addr = text_cursor_ - aligned;
    if (mem_.is_mapped(addr, aligned)) {
      text_cursor_ = addr;
      text_avail_ -= aligned;
      mark_allocated_range(addr, aligned);
      return addr;
    }
    text_avail_ = 0;
  }
  return 0;
}

bool ModuleSpace::ensure_rwx_all() const {
  for (const auto &r : ranges_) {
    if (!mem_.mprotect_rwx(r.first, r.second))
      return false;
  }
  return true;
}

bool ModuleSpace::overlaps_allocated_pages(uintptr_t va, size_t len) const {
  const uintptr_t p_start = Force120HzPlanner::page_align_down(va);
  const size_t p_len = Force120HzPlanner::page_span_bytes(va, len);
  for (const auto &r : ranges_) {
    const uintptr_t r_start = Force120HzPlanner::page_align_down(r.first);
    const size_t r_len = Force120HzPlanner::page_span_bytes(r.first, r.second);
    if (Force120HzPlanner::ranges_overlap(p_start, p_len, r_start, r_len))
      return true;
  }
  return false;
}

void ModuleSpace::mark_allocated_range(uintptr_t addr, size_t len) {
  ranges_.emplace_back(addr, len);
}

} // namespace max::daemon::force_120hz
