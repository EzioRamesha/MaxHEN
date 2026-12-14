/* Host tests for the deep SaveDataStore module. */
#include "test_harness.h"

#include "save_data_store.hpp"
#include <max/fs.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace max::daemon;

std::string make_temp_dir() {
  char tmpl[] = "/tmp/maxhen_save_test_XXXXXX";
  char *d = ::mkdtemp(tmpl);
  return d ? std::string(d) : std::string();
}

void write_text_file(const std::string &path, const std::string &content) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    (void)::write(fd, content.data(), content.size());
    ::close(fd);
  }
}

std::string read_text_file(const std::string &path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return {};
  char buf[256]{};
  const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
  ::close(fd);
  return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

void mkdir_p_test(const std::string &path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    cur += path[i];
    if (path[i] == '/' && cur.size() > 1)
      (void)::mkdir(cur.c_str(), 0755);
  }
  (void)::mkdir(path.c_str(), 0755);
}

int test_discovers_ps5_and_ps4_saves(void) {
  const std::string root = make_temp_dir();
  const std::string home = root + "/home";
  const std::string vault = root + "/vault";

  mkdir_p_test(home + "/10000000/savedata_prospero/PPSA11111");
  mkdir_p_test(home + "/10000000/savedata_prospero_meta/PPSA11111");
  mkdir_p_test(home + "/10000000/savedata/CUSA22222");
  mkdir_p_test(home + "/10000000/savedata_meta/CUSA22222");
  write_text_file(home + "/10000000/savedata_prospero/PPSA11111/slot0.bin", "ps5data");
  write_text_file(home + "/10000000/savedata_prospero_meta/PPSA11111/meta.bin", "ps5meta");
  write_text_file(home + "/10000000/savedata/CUSA22222/save.dat", "ps4data");
  write_text_file(home + "/10000000/savedata_meta/CUSA22222/meta.dat", "ps4meta");

  SaveDataStore store(home, vault);
  const auto saves = store.list_saves("10000000");
  TEST_ASSERT_EQ_INT(4, static_cast<int>(saves.size()));

  const std::string expected_ps5 =
      home + "/10000000/savedata_prospero/PPSA11111";
  const std::string ps5_dir = store.resolve_primary_save_dir("10000000", "PPSA11111");
  TEST_ASSERT_STREQ(expected_ps5.c_str(), ps5_dir.c_str());

  // Sync all to vault must include PS5 savedata_prospero AND PS4 savedata!
  const int synced = store.sync_all_to_vault();
  TEST_ASSERT_EQ_INT(2, synced);
  const std::string v_ps5 =
      read_text_file(vault + "/10000000/PPSA11111/savedata_prospero/slot0.bin");
  const std::string v_ps5_meta =
      read_text_file(vault + "/10000000/PPSA11111/savedata_prospero_meta/meta.bin");
  const std::string v_ps4 =
      read_text_file(vault + "/10000000/CUSA22222/savedata/save.dat");
  TEST_ASSERT_STREQ("ps5data", v_ps5.c_str());
  TEST_ASSERT_STREQ("ps5meta", v_ps5_meta.c_str());
  TEST_ASSERT_STREQ("ps4data", v_ps4.c_str());

  // Delete live PS5 save and auto-restore from vault.
  (void)::unlink((home + "/10000000/savedata_prospero/PPSA11111/slot0.bin").c_str());
  const VaultSyncResult restored = store.sync_title_to_vault("PPSA11111", true);
  TEST_ASSERT_EQ_INT(1, restored.restored_profiles);
  const std::string restored_data =
      read_text_file(home + "/10000000/savedata_prospero/PPSA11111/slot0.bin");
  TEST_ASSERT_STREQ("ps5data", restored_data.c_str());

  // Mirror vault to USB.
  const int mirrored = store.mirror_vault_to_usb(root + "/usb_vault");
  TEST_ASSERT_EQ_INT(2, mirrored);
  const std::string usb_data =
      read_text_file(root + "/usb_vault/10000000/PPSA11111/savedata_prospero/slot0.bin");
  TEST_ASSERT_STREQ("ps5data", usb_data.c_str());
  return 0;
}

int test_tar_roundtrip_and_traversal_rejection(void) {
  const std::string root = make_temp_dir();
  const std::string src = root + "/src";
  const std::string dst = root + "/dst";
  const std::string tar_file = root + "/backup.tar";

  mkdir_p_test(src + "/sub");
  write_text_file(src + "/a.txt", "hello world");
  write_text_file(src + "/sub/b.bin", "0123456789abcdef");

  const uint64_t fp1 = SaveDataStore::fingerprint(src);
  TEST_ASSERT_TRUE(fp1 != 0);
  TEST_ASSERT_TRUE(SaveDataStore::archive_tar(src, tar_file));
  TEST_ASSERT_TRUE(SaveDataStore::extract_tar(tar_file, dst));
  const std::string out_a = read_text_file(dst + "/a.txt");
  const std::string out_b = read_text_file(dst + "/sub/b.bin");
  TEST_ASSERT_STREQ("hello world", out_a.c_str());
  TEST_ASSERT_STREQ("0123456789abcdef", out_b.c_str());

  // Craft a malicious tar with "../escape.txt" and ensure extract_tar rejects it.
  const std::string evil_tar = root + "/evil.tar";
  char hdr[1536]{};
  std::memcpy(hdr, "../escape.txt", 13);
  std::memcpy(hdr + 100, "0000644", 7);
  std::memcpy(hdr + 124, "00000000004", 11);
  hdr[156] = '0';
  std::memcpy(hdr + 257, "ustar", 6);
  std::memcpy(hdr + 512, "evil", 4);
  const int fd = ::open(evil_tar.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  TEST_ASSERT_TRUE(fd >= 0);
  (void)::write(fd, hdr, sizeof(hdr));
  ::close(fd);

  TEST_ASSERT_TRUE(!SaveDataStore::extract_tar(evil_tar, root + "/evil_out"));
  return 0;
}

int test_tar_checksum_truncation_and_staged_rollback(void) {
  const std::string root = make_temp_dir();
  const std::string src = root + "/src";
  const std::string live = root + "/live_save";
  const std::string tar_file = root + "/good.tar";

  mkdir_p_test(src);
  mkdir_p_test(live);
  write_text_file(src + "/slot0.bin", "new_data");
  write_text_file(live + "/slot0.bin", "existing_good_save");
  TEST_ASSERT_TRUE(SaveDataStore::archive_tar(src, tar_file));

  // 1. Corrupt checksum in header -> extract_tar must fail AND preserve live save!
  const std::string bad_csum = root + "/bad_csum.tar";
  {
    const int in_fd = ::open(tar_file.c_str(), O_RDONLY);
    const int out_fd = ::open(bad_csum.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char buf[4096]{};
    const ssize_t n = ::read(in_fd, buf, sizeof(buf));
    TEST_ASSERT_TRUE(n >= 1024);
    buf[148] = '7'; // corrupt stored checksum
    (void)::write(out_fd, buf, static_cast<size_t>(n));
    ::close(in_fd);
    ::close(out_fd);
  }
  TEST_ASSERT_TRUE(!SaveDataStore::extract_tar(bad_csum, live));
  const std::string preserved1 = read_text_file(live + "/slot0.bin");
  TEST_ASSERT_STREQ("existing_good_save", preserved1.c_str());

  // 2. Truncated TAR (missing 512-byte zero EOF trailer) -> must fail AND preserve live save!
  const std::string trunc_tar = root + "/trunc.tar";
  {
    const int in_fd = ::open(tar_file.c_str(), O_RDONLY);
    const int out_fd = ::open(trunc_tar.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char buf[1024]{};
    const ssize_t n = ::read(in_fd, buf, sizeof(buf)); // header + 1 data block, no trailer
    TEST_ASSERT_EQ_INT(1024, static_cast<int>(n));
    (void)::write(out_fd, buf, 1024);
    ::close(in_fd);
    ::close(out_fd);
  }
  TEST_ASSERT_TRUE(!SaveDataStore::extract_tar(trunc_tar, live));
  const std::string preserved2 = read_text_file(live + "/slot0.bin");
  TEST_ASSERT_STREQ("existing_good_save", preserved2.c_str());

  // 3. Valid TAR atomically replaces live save.
  TEST_ASSERT_TRUE(SaveDataStore::extract_tar(tar_file, live));
  const std::string updated = read_text_file(live + "/slot0.bin");
  TEST_ASSERT_STREQ("new_data", updated.c_str());

  // 4. write_file_atomic replaces file cleanly with O_EXCL + fsync + parent-dir fsync.
  const std::string cfg = root + "/cfg.ini";
  TEST_ASSERT_TRUE(write_file_atomic(cfg.c_str(), "v=1\n", 4));
  TEST_ASSERT_TRUE(write_file_atomic(cfg.c_str(), "v=2\n", 4));
  const std::string cfg_out = read_text_file(cfg);
  TEST_ASSERT_STREQ("v=2\n", cfg_out.c_str());
  return 0;
}

} // namespace

extern "C" int test_save_data_store_suite(void) {
  int fails = 0;
  fails += max_test_run("save_data_store.discovers_ps5_and_ps4_saves",
                        test_discovers_ps5_and_ps4_saves);
  fails += max_test_run("save_data_store.tar_roundtrip_and_traversal_rejection",
                        test_tar_roundtrip_and_traversal_rejection);
  fails += max_test_run("save_data_store.tar_checksum_truncation_and_staged_rollback",
                        test_tar_checksum_truncation_and_staged_rollback);
  return fails;
}
