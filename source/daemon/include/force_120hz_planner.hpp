#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace max::daemon::force_120hz {

constexpr uintptr_t kPageMask = 0x3FFFull;
constexpr size_t kPageSize = 0x4000u;
constexpr size_t kScanChunkBytes = 65536u;
constexpr size_t kDataHeadScanLimit = 512u * 1024u;

class TargetPatchMemory {
public:
  virtual ~TargetPatchMemory() = default;
  virtual bool read_contiguous(uintptr_t va, void *dst, size_t max_len,
                               size_t &read_out, size_t &skip_out) const = 0;
  virtual bool is_mapped(uintptr_t va, size_t len) const = 0;
  virtual bool mprotect_rwx(uintptr_t va, size_t len) = 0;
};

struct GotSlotTarget {
  uintptr_t symbol_va = 0;
  uintptr_t hook_va = 0;
  size_t *hits_out = nullptr;
};

struct GotSlotPatch {
  uintptr_t slot_va = 0;
  uintptr_t hook_va = 0;
};

struct ModuleSpaceLayout {
  uintptr_t eh_frame = 0;
  size_t eh_frame_size = 0;
  uintptr_t text_start = 0;
  size_t text_length = 0;
};

class ModuleSpace {
public:
  ModuleSpace(TargetPatchMemory &mem, const ModuleSpaceLayout &layout);

  uintptr_t allocate(size_t bytes);
  bool ensure_rwx_all() const;
  bool overlaps_allocated_pages(uintptr_t va, size_t len) const;

private:
  void mark_allocated_range(uintptr_t addr, size_t len);

  TargetPatchMemory &mem_;
  uintptr_t eh_base_ = 0;
  uintptr_t eh_cursor_ = 0;
  size_t eh_avail_ = 0;
  uintptr_t text_cursor_ = 0;
  size_t text_avail_ = 0;
  std::vector<std::pair<uintptr_t, size_t>> ranges_;
};

class Force120HzPlanner {
public:
  explicit Force120HzPlanner(TargetPatchMemory &mem) : mem_(mem) {}

  static uintptr_t page_align_down(uintptr_t va);
  static size_t page_span_bytes(uintptr_t start_va, size_t len);
  static bool ranges_overlap(uintptr_t a_start, size_t a_len, uintptr_t b_start,
                             size_t b_len);
  static bool is_nathan_drake_collection(std::string_view title_id);
  static uint32_t shellcore_attr3_offset_for_fw(uint32_t fw_major);

  bool scan_shellcore_patterns(uintptr_t start, size_t size, uint32_t fw_major,
                               uintptr_t &call_site_out,
                               bool &is_4arg_out) const;

  size_t scan_got_range(uintptr_t range_start, size_t range_len,
                        const std::vector<GotSlotTarget> &targets,
                        std::vector<uint8_t> &buf, bool stop_on_bss_hole,
                        std::vector<GotSlotPatch> &slots_out) const;

  ModuleSpace make_module_space(const ModuleSpaceLayout &layout) const;

private:
  TargetPatchMemory &mem_;
};

} // namespace max::daemon::force_120hz
