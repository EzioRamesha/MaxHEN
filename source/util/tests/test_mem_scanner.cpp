#include "mem_scanner.hpp"
#include "test_harness.h"

#include <max/tree.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace max::daemon::mem_scan;

class InMemoryProcAdapter final : public ProcessMemory {
public:
  pid_t valid_pid = 42;
  bool alive = true;
  uint64_t image_base = 0x100000;
  std::vector<uint8_t> text_mem;
  std::vector<uint8_t> data_mem;
  uint64_t text_base = 0x100000;
  uint64_t data_base = 0x200000;

  bool find_eboot(pid_t pid, ProcessEbootInfo &out) const override {
    if (pid != valid_pid)
      return false;
    out.image_base = image_base;
    out.sections = {
        {text_base, text_mem.size(), true, false},
        {data_base, data_mem.size(), false, true},
    };
    return true;
  }

  bool read(pid_t pid, uint64_t addr, void *dst, size_t len) const override {
    if (pid != valid_pid || !alive)
      return false;
    if (addr >= text_base && addr + len <= text_base + text_mem.size()) {
      std::memcpy(dst, text_mem.data() + (addr - text_base), len);
      return true;
    }
    if (addr >= data_base && addr + len <= data_base + data_mem.size()) {
      std::memcpy(dst, data_mem.data() + (addr - data_base), len);
      return true;
    }
    return false;
  }

  bool write(pid_t pid, uint64_t addr, const void *src,
             size_t len) const override {
    if (pid != valid_pid || !alive)
      return false;
    if (addr >= data_base && addr + len <= data_base + data_mem.size()) {
      std::memcpy(const_cast<uint8_t *>(data_mem.data()) + (addr - data_base),
                  src, len);
      return true;
    }
    return false;
  }

  bool is_process_alive(pid_t pid) const override {
    return pid == valid_pid && alive;
  }
};

static int test_initial_next_write_and_freeze(void) {
  InMemoryProcAdapter mem;
  mem.data_mem.assign(256, 0);
  uint32_t v100 = 100;
  std::memcpy(mem.data_mem.data() + 0x10, &v100, 4);
  std::memcpy(mem.data_mem.data() + 0x40, &v100, 4);

  MemScanner sc(mem);
  std::vector<ScanHit> hits;
  size_t total = 0;
  uint64_t base = 0;
  std::string err;

  TEST_ASSERT_TRUE(
      sc.initial_scan(42, ValueType::U32, "100", hits, total, base, err));
  TEST_ASSERT_EQ_U64(2u, total);
  TEST_ASSERT_EQ_U64(0x100000u, base);

  // Mutate one candidate upward and narrow with Increased.
  uint32_t v150 = 150;
  std::memcpy(mem.data_mem.data() + 0x40, &v150, 4);
  TEST_ASSERT_TRUE(
      sc.next_scan(42, NextCmp::Increased, "", hits, total, base, err));
  TEST_ASSERT_EQ_U64(1u, total);
  TEST_ASSERT_EQ_U64(0x200040u, hits[0].addr);

  // Write + freeze + dead-process pruning.
  TEST_ASSERT_TRUE(sc.write_value(42, 0x200040u, ValueType::U32, "999", err));
  uint32_t got = 0;
  std::memcpy(&got, mem.data_mem.data() + 0x40, 4);
  TEST_ASSERT_EQ_U64(999u, got);

  TEST_ASSERT_TRUE(sc.set_freeze(42, 0x200040u, ValueType::U32, "777", true));
  TEST_ASSERT_TRUE(sc.tick_freezes());
  std::memcpy(&got, mem.data_mem.data() + 0x40, 4);
  TEST_ASSERT_EQ_U64(777u, got);

  mem.alive = false;
  TEST_ASSERT_TRUE(!sc.tick_freezes());
  TEST_ASSERT_EQ_U64(0u, sc.list_freezes().size());
  return 0;
}

static int test_aob_export_and_adopt(void) {
  char tmpl[] = "/tmp/maxhen_memscan_XXXXXX";
  char *dir = ::mkdtemp(tmpl);
  TEST_ASSERT_TRUE(dir != nullptr);
  const std::string cheats_dir(dir);

  InMemoryProcAdapter mem;
  mem.text_mem.assign(512, 0x90);
  const uint8_t sig[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83};
  std::memcpy(mem.text_mem.data() + 0x120, sig, sizeof(sig));
  mem.data_mem.assign(64, 0);

  MemScanner sc(mem, cheats_dir);
  std::vector<ScanHit> hits;
  size_t total = 0;
  uint64_t base = 0;
  std::string err;

  TEST_ASSERT_TRUE(sc.aob_scan(42, "48 89 ?? 24 08 57 48 83", true, hits,
                               total, base, err));
  TEST_ASSERT_EQ_U64(1u, total);
  TEST_ASSERT_EQ_U64(0x120u, hits[0].offset);

  // Export cheat JSON and adopt a cheat JSON with an AOB signature.
  std::string exported;
  TEST_ASSERT_TRUE(sc.export_cheat_json("PPSA01234", "01.00", "Inf Gold",
                                        0x100120u, ValueType::U32, "9999",
                                        exported, err));
  struct stat st {};
  TEST_ASSERT_EQ_INT(0, ::stat(exported.c_str(), &st));

  const std::string src_cheat = cheats_dir + "/src.json";
  const std::string src_json =
      "{\"mods\":[{\"memory\":[{\"offset\":\"999\",\"on\":\"9090\",\"off\":"
      "\"48895C2408574883\",\"aob\":\"48 89 ?? 24 08 57 48 83\"}]}]}\n";
  const int fd = ::open(src_cheat.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  TEST_ASSERT_TRUE(fd >= 0);
  TEST_ASSERT_EQ_U64(src_json.size(),
                     static_cast<size_t>(::write(fd, src_json.data(),
                                                 src_json.size())));
  ::close(fd);

  std::string adopted;
  size_t reloc = 0, mods = 0;
  TEST_ASSERT_TRUE(sc.adopt_cheat_json(42, "PPSA01234", src_cheat, adopted,
                                       reloc, mods, err));
  TEST_ASSERT_EQ_U64(1u, mods);
  TEST_ASSERT_EQ_U64(1u, reloc);

  (void)rmtree(cheats_dir.c_str());
  return 0;
}

} // namespace

extern "C" int test_mem_scanner_suite(void) {
  int failures = 0;
  failures += max_test_run("initial_next_write_and_freeze", test_initial_next_write_and_freeze);
  failures += max_test_run("aob_export_and_adopt", test_aob_export_and_adopt);
  return failures;
}
