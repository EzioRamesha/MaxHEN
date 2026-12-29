/* Host unit tests for NetMount, SMB2, AudioBridge, TabShifter, Compressor, CrashSym, and AudioPass. */
#include "test_harness.h"

#include "daemon_audiobridge.hpp"
#include "daemon_audiopass.hpp"
#include "daemon_compressor.hpp"
#include "daemon_crashsym.hpp"
#include "daemon_folders.hpp"
#include "daemon_netmount.hpp"
#include "daemon_smb.hpp"
#include "daemon_tabshifter.hpp"
#include "storage_analyzer.hpp"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace max::daemon;

int test_smb2_header_and_path_sandbox(void) {
  uint8_t hdr[64]{};
  hdr[0] = 0xFE;
  hdr[1] = 'S';
  hdr[2] = 'M';
  hdr[3] = 'B';
  hdr[4] = 64;
  hdr[12] = 0x05; // CREATE
  hdr[24] = 42;   // message_id = 42
  hdr[36] = 7;    // tree_id = 7

  smb::Smb2Header parsed;
  TEST_ASSERT_TRUE(smb::parse_smb2_header(hdr, sizeof(hdr), parsed));
  TEST_ASSERT_EQ_INT(0x05, parsed.command);
  TEST_ASSERT_EQ_INT(42, static_cast<int>(parsed.message_id));
  TEST_ASSERT_EQ_INT(7, static_cast<int>(parsed.tree_id));

  hdr[0] = 0x00;
  TEST_ASSERT_TRUE(!smb::parse_smb2_header(hdr, sizeof(hdr), parsed));

  const std::string ok_p = smb::resolve_share_relpath("/mnt/usb0", "games\\PPSA01234");
  const std::string bad_p = smb::resolve_share_relpath("/mnt/usb0", "..\\etc\\passwd");
  TEST_ASSERT_STREQ("/mnt/usb0/games/PPSA01234", ok_p.c_str());
  TEST_ASSERT_STREQ("", bad_p.c_str());
  return 0;
}

int test_tabshifter_varint(void) {
  const uint8_t v1[] = {0x2a};
  uint64_t out = 0;
  TEST_ASSERT_EQ_INT(1, static_cast<int>(tabshifter::decode_sqlite_varint(v1, sizeof(v1), out)));
  TEST_ASSERT_EQ_INT(42, static_cast<int>(out));

  const uint8_t v2[] = {0x81, 0x00};
  TEST_ASSERT_EQ_INT(2, static_cast<int>(tabshifter::decode_sqlite_varint(v2, sizeof(v2), out)));
  TEST_ASSERT_EQ_INT(128, static_cast<int>(out));
  return 0;
}

int test_compressor_roundtrip(void) {
  const std::string base = "/tmp/maxhen_cmp_test";
  const std::string src = base + "/src";
  const std::string arc = base + "/test.maxz";
  const std::string dst = base + "/dst";
  ::mkdir(base.c_str(), 0777);
  ::mkdir(src.c_str(), 0777);
  ::mkdir((src + "/sub").c_str(), 0777);

  {
    std::ofstream f1(src + "/hello.txt", std::ios::binary | std::ios::trunc);
    f1 << "MaxHEN compressor roundtrip test payload!";
    std::ofstream f2(src + "/sub/data.bin", std::ios::binary | std::ios::trunc);
    f2 << "0123456789ABCDEF";
  }

  std::string err;
  TEST_ASSERT_TRUE(compressor::compress_folder_sync(src, arc, 3, err));
  TEST_ASSERT_TRUE(compressor::decompress_archive_sync(arc, dst, err));

  std::ifstream rf(dst + "/hello.txt", std::ios::binary);
  std::string got((std::istreambuf_iterator<char>(rf)),
                  std::istreambuf_iterator<char>());
  TEST_ASSERT_STREQ("MaxHEN compressor roundtrip test payload!", got.c_str());

  ::unlink((src + "/hello.txt").c_str());
  ::unlink((src + "/sub/data.bin").c_str());
  ::unlink((dst + "/hello.txt").c_str());
  ::unlink((dst + "/sub/data.bin").c_str());
  ::unlink(arc.c_str());
  return 0;
}

int test_crashsym_resolver(void) {
  std::vector<crashsym::ElfSymbol> syms = {
      {0x1000, 0x100, "daemon_init"},
      {0x2000, 0x200, "handle_client"},
  };
  auto r = crashsym::resolve_address(syms, "daemon.elf", 0x2040);
  TEST_ASSERT_TRUE(r.matched);
  TEST_ASSERT_STREQ("handle_client", r.symbol_name.c_str());
  TEST_ASSERT_EQ_INT(0x40, static_cast<int>(r.offset));
  return 0;
}

int test_audiopass_and_audiobridge_host(void) {
  std::string err;
  TEST_ASSERT_TRUE(audiopass::set_mode(10, &err));
  TEST_ASSERT_EQ_INT(10, audiopass::status().active_mode);
  audiopass::reset_on_exit();
  TEST_ASSERT_EQ_INT(0xFF, audiopass::status().active_mode);

  TEST_ASSERT_TRUE(audiobridge::start(&err));
  audiobridge::set_gain(150);
  TEST_ASSERT_EQ_INT(150, audiobridge::status().gain_pct);
  audiobridge::stop();
  TEST_ASSERT_TRUE(!audiobridge::status().running);
  return 0;
}

int test_netmount_host(void) {
  std::string err;
  TEST_ASSERT_TRUE(netmount::mount_game("", "PPSA01234", "/tmp/game", err));
  TEST_ASSERT_EQ_INT(1, static_cast<int>(netmount::list_mounts().size()));
  TEST_ASSERT_TRUE(netmount::unmount_game("PPSA01234", err));
  TEST_ASSERT_EQ_INT(0, static_cast<int>(netmount::list_mounts().size()));
  return 0;
}

int test_folders_crud_host(void) {
  const std::string fp = "/tmp/maxhen_folders_test.json";
  ::unlink(fp.c_str());
  std::string err;
  TEST_ASSERT_TRUE(folders::create_folder("Action", {"PPSA01234", "CUSA00001"}, err, fp));
  TEST_ASSERT_TRUE(folders::rename_folder("Action", "Favorites", err, fp));
  auto list = folders::list_folders(fp);
  TEST_ASSERT_EQ_INT(1, static_cast<int>(list.size()));
  TEST_ASSERT_STREQ("Favorites", list[0].name.c_str());
  TEST_ASSERT_TRUE(folders::delete_folder("Favorites", err, fp));
  TEST_ASSERT_EQ_INT(0, static_cast<int>(folders::list_folders(fp).size()));
  ::unlink(fp.c_str());
  return 0;
}

int test_storage_analyzer_host(void) {
  const std::string root = "/tmp/maxhen_stor_test_" + std::to_string(::getpid());
  auto make_dirs = [&](const std::string &rel) {
    std::string cur = root;
    ::mkdir(cur.c_str(), 0755);
    size_t pos = 0;
    while (pos < rel.size()) {
      size_t slash = rel.find('/', pos);
      if (slash == std::string::npos) slash = rel.size();
      const std::string seg = rel.substr(pos, slash - pos);
      if (!seg.empty()) {
        cur += "/" + seg;
        ::mkdir(cur.c_str(), 0755);
      }
      pos = slash + 1;
    }
  };
  auto write_test_file = [&](const std::string &rel, const std::string &data) {
    const size_t slash = rel.rfind('/');
    if (slash != std::string::npos) make_dirs(rel.substr(0, slash));
    std::ofstream ofs(root + rel, std::ios::binary | std::ios::trunc);
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
  };

  // 1. Update residue check (PS5-Cleanup rest_ordner.h)
  write_test_file("/user/app/PPSA99991/delta.pkg", std::string(1024, 'A'));
  write_test_file("/user/app/PPSA99991/latest.pbm", "pbm");
  TEST_ASSERT_TRUE(storage_analyzer::has_only_update_residue(root + "/user/app/PPSA99991"));
  write_test_file("/user/app/PPSA24913/eboot.bin", std::string(4096, 'E'));
  write_test_file("/user/app/PPSA24913/sce_sys/param.json", "{\"titleName\":\"Ace Test\"}");
  TEST_ASSERT_TRUE(!storage_analyzer::has_only_update_residue(root + "/user/app/PPSA24913"));

  // 2. Per-game size aggregation + mount.lnk + save file mtime
  write_test_file("/user/patch/PPSA24913/patch.pkg", std::string(2048, 'P'));
  write_test_file("/user/home/10000000/savedata_prospero/PPSA24913/sd.bin", std::string(512, 'S'));
  write_test_file("/mnt/usb0/dumps/PPSA24913/big.bin", std::string(8192, 'D'));
  write_test_file("/user/app/PPSA24913/mount.lnk", "/mnt/usb0/dumps/PPSA24913\n");
  const auto games = storage_analyzer::analyze_games(root);
  TEST_ASSERT_EQ_INT(1, static_cast<int>(games.size()));
  TEST_ASSERT_STREQ("PPSA24913", games[0].title_id.c_str());
  TEST_ASSERT_STREQ("Ace Test", games[0].name.c_str());
  TEST_ASSERT_TRUE(games[0].total_bytes >= 8192);
  TEST_ASSERT_TRUE(games[0].last_saved > 0);

  // 3. PKG header parser
  std::string pkg_hdr(0x80, '\0');
  pkg_hdr[0] = 0x7F; pkg_hdr[1] = 'C'; pkg_hdr[2] = 'N'; pkg_hdr[3] = 'T';
  pkg_hdr[0x0F] = 0x1A;
  const std::string cid = "EP0700-PPSA24913_00-TEST000000000000";
  std::memcpy(&pkg_hdr[0x40], cid.data(), cid.size());
  write_test_file("/data/pkg/game.pkg", pkg_hdr);
  std::string pkg_tid;
  char pkg_kind = '\0';
  TEST_ASSERT_TRUE(storage_analyzer::parse_pkg_header(root + "/data/pkg/game.pkg", pkg_tid, pkg_kind));
  TEST_ASSERT_STREQ("PPSA24913", pkg_tid.c_str());
  TEST_ASSERT_EQ_INT('b', pkg_kind);

  // Patch PKG for title without patch dir must be "review", not "safe"
  std::string dlc_hdr = pkg_hdr;
  dlc_hdr[0x0F] = 0x1B;
  write_test_file("/data/pkg/dlc.pkg", dlc_hdr);

  // 4. Tree walk + Cleanup scan (including numeric DB log exclusion & jailbreak protection)
  const auto tr = storage_analyzer::analyze_tree("/user", 20, root);
  TEST_ASSERT_TRUE(tr.ok);
  TEST_ASSERT_TRUE(tr.children.size() >= 2);

  write_test_file("/data/crash1.prosperodmp", std::string(2048, 'C'));
  write_test_file("/data/000123.log", std::string(2 * 1024 * 1024, 'L'));
  write_test_file("/user/appmeta/PPSA01650/icon0.png", std::string(1024, 'I'));

  const std::time_t future_now = std::time(nullptr) + 7200;
  const auto items = storage_analyzer::scan_cleanup(root, future_now);
  bool saw_crash = false, saw_residue = false, saw_db_log = false, saw_protected = false, dlc_is_review = false;
  for (const auto &it : items) {
    if (it.path == "/data/crash1.prosperodmp" && it.tier == "safe") saw_crash = true;
    if (it.path == "/user/app/PPSA99991" && it.category == "update_residue") saw_residue = true;
    if (it.path == "/data/000123.log") saw_db_log = true;
    if (it.title_id == "PPSA01650" && it.protected_item) saw_protected = true;
    if (it.path == "/data/pkg/dlc.pkg" && it.tier == "review") dlc_is_review = true;
  }
  TEST_ASSERT_TRUE(saw_crash);
  TEST_ASSERT_TRUE(saw_residue);
  TEST_ASSERT_TRUE(!saw_db_log);
  TEST_ASSERT_TRUE(saw_protected);
  TEST_ASSERT_TRUE(dlc_is_review);

  // 5. Dry-run vs real clean_selected
  const auto dry = storage_analyzer::clean_selected({"/data/crash1.prosperodmp"}, true, root);
  TEST_ASSERT_EQ_INT(1, dry.removed);
  struct stat st {};
  TEST_ASSERT_TRUE(::stat((root + "/data/crash1.prosperodmp").c_str(), &st) == 0);
  const auto real_del = storage_analyzer::clean_selected({"/data/crash1.prosperodmp"}, false, root);
  TEST_ASSERT_EQ_INT(1, real_del.removed);
  TEST_ASSERT_TRUE(::stat((root + "/data/crash1.prosperodmp").c_str(), &st) != 0);

  return 0;
}

} // namespace

extern "C" int test_new_features_suite(void) {
  int failures = 0;
  const struct {
    const char *name;
    int (*fn)(void);
  } cases[] = {
      {"smb2_header_and_path_sandbox", test_smb2_header_and_path_sandbox},
      {"tabshifter_varint", test_tabshifter_varint},
      {"compressor_roundtrip", test_compressor_roundtrip},
      {"crashsym_resolver", test_crashsym_resolver},
      {"audiopass_and_audiobridge_host", test_audiopass_and_audiobridge_host},
      {"netmount_host", test_netmount_host},
      {"folders_crud_host", test_folders_crud_host},
      {"storage_analyzer_host", test_storage_analyzer_host},
  };
  for (const auto &c : cases) {
    if (c.fn() != 0) {
      failures++;
    }
  }
  return failures;
}
