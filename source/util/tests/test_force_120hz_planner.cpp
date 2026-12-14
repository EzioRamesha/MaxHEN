#include "aob_pattern.hpp"
#include "force_120hz_planner.hpp"
#include "test_harness.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>

namespace {

using namespace max::daemon::aob;
using namespace max::daemon::force_120hz;

class FakePatchMemory final : public TargetPatchMemory {
public:
  struct Region {
    uintptr_t base = 0;
    std::vector<uint8_t> data;
  };

  std::vector<Region> regions;
  std::vector<std::pair<uintptr_t, size_t>> rwx_calls;
  bool fail_mprotect = false;

  void add_region(uintptr_t base, std::vector<uint8_t> data) {
    regions.push_back({base, std::move(data)});
  }

  bool read_contiguous(uintptr_t va, void *dst, size_t max_len,
                       size_t &read_out, size_t &skip_out) const override {
    read_out = 0;
    skip_out = std::min(kPageSize, max_len);
    for (const auto &r : regions) {
      if (va >= r.base && va < r.base + r.data.size()) {
        const size_t off = static_cast<size_t>(va - r.base);
        const size_t avail = r.data.size() - off;
        const size_t n = std::min(max_len, avail);
        std::memcpy(dst, r.data.data() + off, n);
        read_out = n;
        return true;
      }
    }
    return false;
  }

  bool is_mapped(uintptr_t va, size_t len) const override {
    for (const auto &r : regions) {
      if (va >= r.base && va + len <= r.base + r.data.size())
        return true;
    }
    return false;
  }

  bool mprotect_rwx(uintptr_t va, size_t len) override {
    rwx_calls.emplace_back(va, len);
    return !fail_mprotect;
  }
};

static int test_aob_pattern_parse_and_find(void) {
  CompiledAob pat;
  TEST_ASSERT_TRUE(parse_pattern("48 8B ? ?? 90,AA-BB:CC", pat));
  TEST_ASSERT_EQ_U64(8u, pat.size());
  TEST_ASSERT_EQ_U64(0x48u, pat.bytes[0].value);
  TEST_ASSERT_TRUE(!pat.bytes[0].wildcard);
  TEST_ASSERT_TRUE(pat.bytes[2].wildcard);
  TEST_ASSERT_TRUE(pat.bytes[3].wildcard);
  TEST_ASSERT_EQ_U64(0xCCu, pat.bytes[7].value);

  const uint8_t buf[] = {0x00, 0x48, 0x8B, 0x11, 0x22, 0x90, 0xAA, 0xBB, 0xCC,
                         0x48, 0x8B, 0x99, 0x88, 0x90, 0xAA, 0xBB, 0xCC};
  TEST_ASSERT_EQ_U64(1u, find_first(pat, buf, sizeof(buf)));

  std::vector<size_t> all;
  find_all(pat, buf, sizeof(buf), all);
  TEST_ASSERT_EQ_U64(2u, all.size());
  TEST_ASSERT_EQ_U64(1u, all[0]);
  TEST_ASSERT_EQ_U64(9u, all[1]);

  CompiledAob bad;
  TEST_ASSERT_TRUE(!parse_pattern("48 ZZ", bad));
  TEST_ASSERT_TRUE(!parse_pattern("", bad));
  return 0;
}

static int test_fw_offsets_and_page_math(void) {
  TEST_ASSERT_EQ_U64(0u, Force120HzPlanner::shellcore_attr3_offset_for_fw(0));
  TEST_ASSERT_EQ_U64(0x274u, Force120HzPlanner::shellcore_attr3_offset_for_fw(0x1000u));
  TEST_ASSERT_EQ_U64(0x1FCu, Force120HzPlanner::shellcore_attr3_offset_for_fw(0x1200u));
  TEST_ASSERT_EQ_U64(0x21Cu, Force120HzPlanner::shellcore_attr3_offset_for_fw(0x1400u));

  TEST_ASSERT_EQ_U64(0x12000u, Force120HzPlanner::page_align_down(0x12345u));
  TEST_ASSERT_EQ_U64(0x2000u, Force120HzPlanner::page_span_bytes(0x12FFF, 2));
  TEST_ASSERT_TRUE(Force120HzPlanner::ranges_overlap(0x1000, 0x1000, 0x1800, 0x1000));
  TEST_ASSERT_TRUE(!Force120HzPlanner::ranges_overlap(0x1000, 0x1000, 0x2000, 0x1000));

  TEST_ASSERT_TRUE(Force120HzPlanner::is_nathan_drake_collection("CUSA02320"));
  TEST_ASSERT_TRUE(!Force120HzPlanner::is_nathan_drake_collection("PPSA01234"));
  return 0;
}

static int test_module_space_and_got_scan(void) {
  FakePatchMemory mem;
  mem.add_region(0x400000, std::vector<uint8_t>(0x2000, 0));

  Force120HzPlanner planner(mem);
  ModuleSpaceLayout layout{};
  layout.eh_frame = 0x400008;
  layout.eh_frame_size = 0x400;
  ModuleSpace space = planner.make_module_space(layout);

  const uintptr_t a1 = space.allocate(104);
  const uintptr_t a2 = space.allocate(64);
  TEST_ASSERT_EQ_U64(0x400010u, a1);
  TEST_ASSERT_EQ_U64(0x400080u, a2);
  TEST_ASSERT_TRUE(space.overlaps_allocated_pages(0x400F00, 16));
  TEST_ASSERT_TRUE(!space.overlaps_allocated_pages(0x401000, 16));
  TEST_ASSERT_TRUE(space.ensure_rwx_all());
  TEST_ASSERT_EQ_U64(2u, mem.rwx_calls.size());

  // GOT slot scan
  std::vector<uint8_t> got(0x100, 0);
  const uint64_t sym = 0x7FFF112233445566ULL;
  const uint64_t hook = 0x400010ULL;
  std::memcpy(got.data() + 0x20, &sym, sizeof(sym));
  std::memcpy(got.data() + 0x68, &sym, sizeof(sym));
  mem.add_region(0x500000, got);

  size_t hits = 0;
  std::vector<GotSlotTarget> targets = {{sym, hook, &hits}};
  std::vector<GotSlotPatch> patches;
  std::vector<uint8_t> scratch(4096);
  const size_t found = planner.scan_got_range(
      0x500000, got.size(), targets, scratch, false, patches);
  TEST_ASSERT_EQ_U64(2u, found);
  TEST_ASSERT_EQ_U64(2u, hits);
  TEST_ASSERT_EQ_U64(0x500020u, patches[0].slot_va);
  TEST_ASSERT_EQ_U64(0x500068u, patches[1].slot_va);
  return 0;
}

static int test_shellcore_pattern_scan(void) {
  FakePatchMemory mem;
  std::vector<uint8_t> text(0x2000, 0x90);
  const uint8_t pat700[] = {0x49, 0x8b, 0x76, 0x10, 0x4c, 0x89, 0xef,
                            0x4c, 0x89, 0xe2, 0xe8, 0x11, 0x22, 0x33,
                            0x44, 0x85, 0xc0, 0x0f, 0x89};
  std::memcpy(text.data() + 0x123, pat700, sizeof(pat700));
  mem.add_region(0x800000, text);

  Force120HzPlanner planner(mem);
  uintptr_t call_site = 0;
  bool is_4arg = true;
  TEST_ASSERT_TRUE(planner.scan_shellcore_patterns(0x800000, text.size(),
                                                   0x700u, call_site, is_4arg));
  TEST_ASSERT_EQ_U64(0x800123u + 10u, call_site);
  TEST_ASSERT_TRUE(!is_4arg);
  return 0;
}

} // namespace

extern "C" int test_force_120hz_planner_suite(void) {
  int failures = 0;
  failures += max_test_run("aob_pattern_parse_and_find", test_aob_pattern_parse_and_find);
  failures += max_test_run("fw_offsets_and_page_math", test_fw_offsets_and_page_math);
  failures += max_test_run("module_space_and_got_scan", test_module_space_and_got_scan);
  failures += max_test_run("shellcore_pattern_scan", test_shellcore_pattern_scan);
  return failures;
}
