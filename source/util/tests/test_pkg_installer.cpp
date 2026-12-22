/* Host tests for the deep daemon PkgInstaller module. */
#include "test_harness.h"

#include "daemon_pkg_installer.hpp"
#include "pkg_meta_reader.hpp"
#include "ps5_pkg_builder.hpp"
#include "ps5_pkg_crypto.hpp"

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace max::daemon;

class FakeBackend final : public PkgInstallBackend {
public:
  bool should_succeed = true;
  int calls = 0;
  std::string last_uri;
  std::string last_cid;
  uint64_t last_size = 0;

  bool install(const std::string &uri, const std::string &content_id,
               uint64_t pkg_size) override {
    ++calls;
    last_uri = uri;
    last_cid = content_id;
    last_size = pkg_size;
    return should_succeed;
  }
};

std::string make_temp_dir() {
  char tmpl[] = "/tmp/maxhen_pkg_test_XXXXXX";
  char *d = ::mkdtemp(tmpl);
  return d ? std::string(d) : std::string();
}

bool write_fake_pkg(const std::string &path, const std::string &cid,
                    uint32_t content_type, uint32_t flags) {
  std::vector<unsigned char> buf(0x500, 0);
  std::memcpy(buf.data(), "\x7f" "CNT", 4);
  if (cid.size() == 36)
    std::memcpy(buf.data() + 0x40, cid.data(), 36);
  buf[0x74] = static_cast<unsigned char>((content_type >> 24) & 0xFF);
  buf[0x75] = static_cast<unsigned char>((content_type >> 16) & 0xFF);
  buf[0x76] = static_cast<unsigned char>((content_type >> 8) & 0xFF);
  buf[0x77] = static_cast<unsigned char>(content_type & 0xFF);
  buf[0x78] = static_cast<unsigned char>((flags >> 24) & 0xFF);
  buf[0x79] = static_cast<unsigned char>((flags >> 16) & 0xFF);
  buf[0x7A] = static_cast<unsigned char>((flags >> 8) & 0xFF);
  buf[0x7B] = static_cast<unsigned char>(flags & 0xFF);
  const uint64_t sz = buf.size();
  for (unsigned i = 0; i < 8; ++i)
    buf[0x430 + i] = static_cast<unsigned char>((sz >> ((7 - i) * 8)) & 0xFF);

  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    return false;
  const ssize_t n = ::write(fd, buf.data(), buf.size());
  ::close(fd);
  return n == static_cast<ssize_t>(buf.size());
}

int test_rejects_unsafe_and_missing_paths(void) {
  FakeBackend primary;
  PkgInstaller installer(&primary, nullptr, {});

  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::InvalidPath),
                     static_cast<int>(installer.install({"", {}, 0, false}).status));
  TEST_ASSERT_EQ_INT(
      static_cast<int>(PkgInstallStatus::InvalidPath),
      static_cast<int>(installer.install({"../evil.pkg", {}, 0, false}).status));
  TEST_ASSERT_EQ_INT(
      static_cast<int>(PkgInstallStatus::InvalidPath),
      static_cast<int>(
          installer.install({"/data/../etc/passwd", {}, 0, false}).status));
  TEST_ASSERT_EQ_INT(
      static_cast<int>(PkgInstallStatus::NotFound),
      static_cast<int>(
          installer.install({"/tmp/nonexistent_maxhen_12345.pkg", {}, 0, false})
              .status));
  TEST_ASSERT_EQ_INT(0, primary.calls);
  return 0;
}

int test_base_game_already_installed_and_force(void) {
  const std::string root = make_temp_dir();
  TEST_ASSERT_TRUE(!root.empty());
  const std::string app_root = root + "/app";
  TEST_ASSERT_EQ_INT(0, ::mkdir(app_root.c_str(), 0755));
  TEST_ASSERT_EQ_INT(0, ::mkdir((app_root + "/PPSA12345").c_str(), 0755));

  const std::string pkg = root + "/game.pkg";
  const std::string cid = "UP0001-PPSA12345_00-TESTGAME00000001";
  TEST_ASSERT_TRUE(write_fake_pkg(pkg, cid, 0x1au, 0));

  FakeBackend primary;
  PkgInstaller installer(&primary, nullptr, {app_root});

  // Duplicate base game blocked by default.
  const PkgInstallResult blocked = installer.install({pkg, {}, 0, false});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::AlreadyInstalled),
                     static_cast<int>(blocked.status));
  TEST_ASSERT_STREQ("PPSA12345", blocked.title_id.c_str());
  TEST_ASSERT_EQ_INT(0, primary.calls);

  // Explicit force allows reinstall.
  const PkgInstallResult forced = installer.install({pkg, {}, 0, true});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::Started),
                     static_cast<int>(forced.status));
  TEST_ASSERT_EQ_INT(1, primary.calls);
  TEST_ASSERT_STREQ(cid.c_str(), primary.last_cid.c_str());
  TEST_ASSERT_EQ_U64(0x500u, primary.last_size);

  (void)::unlink(pkg.c_str());
  (void)::rmdir((app_root + "/PPSA12345").c_str());
  (void)::rmdir(app_root.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

int test_patch_and_dlc_allowed_when_base_installed(void) {
  const std::string root = make_temp_dir();
  const std::string app_root = root + "/app";
  TEST_ASSERT_EQ_INT(0, ::mkdir(app_root.c_str(), 0755));
  TEST_ASSERT_EQ_INT(0, ::mkdir((app_root + "/CUSA54321").c_str(), 0755));

  const std::string patch_pkg = root + "/patch.pkg";
  const std::string dlc_pkg = root + "/dlc.pkg";
  const std::string cid = "UP0001-CUSA54321_00-TESTPATCH0000001";
  TEST_ASSERT_TRUE(write_fake_pkg(patch_pkg, cid, 0x1eu, 0));
  TEST_ASSERT_TRUE(write_fake_pkg(dlc_pkg, cid, 0x1bu, 0));

  FakeBackend primary;
  PkgInstaller installer(&primary, nullptr, {app_root});

  const PkgInstallResult r1 = installer.install({patch_pkg, {}, 0, false});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::Started),
                     static_cast<int>(r1.status));
  TEST_ASSERT_TRUE(r1.is_patch_or_dlc);

  const PkgInstallResult r2 = installer.install({dlc_pkg, {}, 0, false});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::Started),
                     static_cast<int>(r2.status));
  TEST_ASSERT_TRUE(r2.is_patch_or_dlc);
  TEST_ASSERT_EQ_INT(2, primary.calls);

  (void)::unlink(patch_pkg.c_str());
  (void)::unlink(dlc_pkg.c_str());
  (void)::rmdir((app_root + "/CUSA54321").c_str());
  (void)::rmdir(app_root.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

int test_http_uri_and_fallback_order(void) {
  FakeBackend primary;
  FakeBackend fallback;
  primary.should_succeed = false;
  fallback.should_succeed = true;

  PkgInstaller installer(&primary, &fallback, {});
  const PkgInstallResult res = installer.install(
      {"http://127.0.0.1:9080/api/pkg/stream/1/game.pkg",
       "UP0001-PPSA99999_00-STREAMTEST000001", 4096, false});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::Started),
                     static_cast<int>(res.status));
  TEST_ASSERT_EQ_INT(1, primary.calls);
  TEST_ASSERT_EQ_INT(1, fallback.calls);
  TEST_ASSERT_EQ_U64(4096u, fallback.last_size);

  fallback.should_succeed = false;
  const PkgInstallResult fail = installer.install(
      {"http://127.0.0.1:9080/api/pkg/stream/2/game.pkg", {}, 0, false});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::BackendFailed),
                     static_cast<int>(fail.status));
  return 0;
}

int test_local_symlink_canonicalization_and_fallback(void) {
  const std::string root = make_temp_dir();
  TEST_ASSERT_TRUE(!root.empty());
  const std::string real_pkg = root + "/real_game.pkg";
  const std::string link_pkg = root + "/link_game.pkg";
  const std::string cid = "UP0001-PPSA54321_00-SYMLINKTEST00001";
  TEST_ASSERT_TRUE(write_fake_pkg(real_pkg, cid, 0x1au, 0));
  TEST_ASSERT_EQ_INT(0, ::symlink(real_pkg.c_str(), link_pkg.c_str()));

  FakeBackend primary;
  FakeBackend fallback;
  primary.should_succeed = false;
  fallback.should_succeed = true;

  PkgInstaller installer(&primary, &fallback, {});
  const PkgInstallResult res = installer.install({link_pkg, {}, 0, false});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::Started),
                     static_cast<int>(res.status));
  TEST_ASSERT_EQ_INT(1, primary.calls);
  TEST_ASSERT_EQ_INT(1, fallback.calls);
  TEST_ASSERT_TRUE(primary.last_uri.find("real_game.pkg") != std::string::npos);
  TEST_ASSERT_STREQ(cid.c_str(), fallback.last_cid.c_str());
  TEST_ASSERT_EQ_U64(0x500u, fallback.last_size);

  (void)::unlink(link_pkg.c_str());
  (void)::unlink(real_pkg.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

int test_rejects_truncated_pkg_and_addon_filename(void) {
  const std::string root = "/tmp/maxhen_pkg_trunc_test";
  const std::string app_dir = root + "/CUSA12345";
  const std::string pkg_path = root + "/trunc.pkg";
  (void)::mkdir(root.c_str(), 0755);
  (void)::mkdir(app_dir.c_str(), 0755);

  const std::string cid = "UP0001-CUSA12345_00-GAMETITLE0000001";
  TEST_ASSERT_TRUE(write_fake_pkg(pkg_path, cid, 0x1a, 0));
  TEST_ASSERT_EQ_INT(0, ::truncate(pkg_path.c_str(), 0x450));

  FakeBackend primary;
  PkgInstaller installer(&primary, nullptr, {root});
  const PkgInstallResult res = installer.install({pkg_path, {}, 0, false});
  TEST_ASSERT_EQ_INT(static_cast<int>(PkgInstallStatus::InvalidPath),
                     static_cast<int>(res.status));
  TEST_ASSERT_EQ_INT(0, primary.calls);

  std::string found_tid;
  TEST_ASSERT_TRUE(!installer.is_filename_base_installed(
      "CUSA12345_ADDON_01.pkg", found_tid));
  TEST_ASSERT_TRUE(!installer.is_filename_base_installed(
      "CUSA12345_BACKPORT_505.pkg", found_tid));
  TEST_ASSERT_TRUE(
      installer.is_filename_base_installed("CUSA12345_BASE.pkg", found_tid));
  TEST_ASSERT_STREQ("CUSA12345", found_tid.c_str());

  TEST_ASSERT_TRUE(
      PkgInstaller::is_staged_pkg_path("/data/MaxHEN/pkgs/game.pkg"));
  TEST_ASSERT_TRUE(
      !PkgInstaller::is_staged_pkg_path("/data/MaxHEN/pkgs/../evil.pkg"));
  TEST_ASSERT_TRUE(!PkgInstaller::is_staged_pkg_path("/mnt/usb0/game.pkg"));

  const std::string st_json = pkg_install_status_json();
  TEST_ASSERT_TRUE(st_json.find("\"ok\":true,\"items\":[") != std::string::npos);

  static constexpr const char kParamJson[] =
      "{\"titleId\":\"PPSA01234\",\"contentId\":\"UP0001-PPSA01234_00-TESTGAME00000001\","
      "\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":\"gd\","
      "\"localizedParameters\":{\"en-US\":{\"titleName\":\"Test Game\"}}}";
  const auto pmeta = max::daemon::parse_param_json_bytes(
      reinterpret_cast<const uint8_t *>(kParamJson), sizeof(kParamJson) - 1);
  TEST_ASSERT_TRUE(pmeta.valid);
  TEST_ASSERT_STREQ("PPSA01234", pmeta.title_id.c_str());
  TEST_ASSERT_STREQ("Test Game", pmeta.title.c_str());
  TEST_ASSERT_STREQ("01.000.000", pmeta.version.c_str());

  const std::string game_dir = root + "/PPSA01234";
  const std::string sce_dir = game_dir + "/sce_sys";
  (void)::mkdir(game_dir.c_str(), 0755);
  (void)::mkdir(sce_dir.c_str(), 0755);
  {
    FILE *fp = std::fopen((sce_dir + "/param.json").c_str(), "wb");
    TEST_ASSERT_TRUE(fp != nullptr);
    (void)std::fwrite(kParamJson, 1, sizeof(kParamJson) - 1, fp);
    std::fclose(fp);
    static constexpr uint8_t kTinyPng[12] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a,
                                             0x1a, 0x0a, 0,   0,   0,    0};
    FILE *ip = std::fopen((sce_dir + "/icon0.png").c_str(), "wb");
    TEST_ASSERT_TRUE(ip != nullptr);
    (void)std::fwrite(kTinyPng, 1, sizeof(kTinyPng), ip);
    std::fclose(ip);
  }
  const auto info1 = max::daemon::resolve_entry_title_info(game_dir, true);
  TEST_ASSERT_STREQ("Test Game", info1.title.c_str());
  TEST_ASSERT_TRUE(info1.has_icon);
  const auto info2 = max::daemon::resolve_entry_title_info(game_dir, true);
  TEST_ASSERT_STREQ("Test Game", info2.title.c_str());
  TEST_ASSERT_TRUE(info2.has_icon);

  (void)::unlink((sce_dir + "/icon0.png").c_str());
  (void)::unlink((sce_dir + "/param.json").c_str());
  (void)::rmdir(sce_dir.c_str());
  (void)::rmdir(game_dir.c_str());
  (void)::unlink(pkg_path.c_str());
  (void)::rmdir(app_dir.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

int test_ps5_pkg_builder_crypto_and_roundtrip(void) {
  static constexpr uint8_t kCrcIn[9] = {'1', '2', '3', '4', '5',
                                        '6', '7', '8', '9'};
  TEST_ASSERT_EQ_U64(0xE3069283u,
                     max::daemon::ps5_pkg::crc32c(kCrcIn, sizeof(kCrcIn)));

  const auto s3 = max::daemon::ps5_pkg::sha3_256(nullptr, 0);
  TEST_ASSERT_EQ_INT(0xa7, s3[0]);
  TEST_ASSERT_EQ_INT(0xff, s3[1]);
  TEST_ASSERT_EQ_INT(0xc6, s3[2]);
  TEST_ASSERT_EQ_INT(0x4a, s3[31]);

  // RFC 4231 Test Case 2: key="Jefe", data="what do ya want for nothing?"
  static constexpr uint8_t kHmacKey[4] = {'J', 'e', 'f', 'e'};
  static constexpr char kHmacData[] = "what do ya want for nothing?";
  const auto hm = max::daemon::ps5_pkg::hmac_sha256(
      kHmacKey, sizeof(kHmacKey),
      reinterpret_cast<const uint8_t *>(kHmacData), sizeof(kHmacData) - 1);
  TEST_ASSERT_EQ_INT(0x5b, hm[0]);
  TEST_ASSERT_EQ_INT(0xdc, hm[1]);
  TEST_ASSERT_EQ_INT(0xc1, hm[2]);
  TEST_ASSERT_EQ_INT(0x43, hm[31]);

  const uint8_t dk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  const uint8_t tk[16] = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
  max::daemon::ps5_pkg::Aes128Xts xts(dk, tk);
  uint8_t blk[64]{};
  for (int i = 0; i < 64; ++i)
    blk[i] = static_cast<uint8_t>(i);
  xts.encrypt_unit(blk, sizeof(blk), 7);
  TEST_ASSERT_TRUE(blk[0] != 0 || blk[1] != 1);
  xts.decrypt_unit(blk, sizeof(blk), 7);
  for (int i = 0; i < 64; ++i)
    TEST_ASSERT_EQ_INT(i, blk[i]);

  const std::string root = make_temp_dir();
  const std::string src = root + "/src";
  const std::string sce = src + "/sce_sys";
  const std::string out_pkg = root + "/out.pkg";
  TEST_ASSERT_EQ_INT(0, ::mkdir(src.c_str(), 0755));
  TEST_ASSERT_EQ_INT(0, ::mkdir(sce.c_str(), 0755));

  static constexpr const char kParamJson[] =
      "{\"titleId\":\"PPSA01234\",\"contentId\":\"UP0001-PPSA01234_00-TESTGAME00000001\","
      "\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":\"gd\","
      "\"localizedParameters\":{\"en-US\":{\"titleName\":\"Test Game\"}}}";
  static constexpr uint8_t kTinyPng[12] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a,
                                           0x1a, 0x0a, 1,   2,   3,    4};
  static constexpr uint8_t kEboot[8] = {0x7F, 'E', 'L', 'F', 2, 1, 1, 0};
  auto write_bin = [](const std::string &p, const void *d, size_t n) {
    FILE *f = std::fopen(p.c_str(), "wb");
    if (!f) return false;
    const size_t w = std::fwrite(d, 1, n, f);
    std::fclose(f);
    return w == n;
  };
  TEST_ASSERT_TRUE(write_bin(sce + "/param.json", kParamJson, sizeof(kParamJson) - 1));
  TEST_ASSERT_TRUE(write_bin(sce + "/icon0.png", kTinyPng, sizeof(kTinyPng)));
  TEST_ASSERT_TRUE(write_bin(src + "/eboot.bin", kEboot, sizeof(kEboot)));

  max::daemon::ps5_pkg::Ps5PkgBuildOptions opts{};
  opts.source_dir = src;
  opts.output_path = out_pkg;
  opts.deterministic_zero_seed = true;
  std::atomic<bool> cancel{false};
  const auto res = max::daemon::ps5_pkg::build_ps5_fpkg(opts, nullptr, cancel);
  TEST_ASSERT_TRUE(res.ok);
  TEST_ASSERT_TRUE(res.package_size > 0x10000u);
  TEST_ASSERT_STREQ("UP0001-PPSA01234_00-TESTGAME00000001", res.content_id.c_str());

  FILE *pf = std::fopen(out_pkg.c_str(), "rb");
  TEST_ASSERT_TRUE(pf != nullptr);
  uint8_t magic[4]{};
  TEST_ASSERT_EQ_U64(4, std::fread(magic, 1, 4, pf));
  std::fclose(pf);
  TEST_ASSERT_EQ_INT(0x7F, magic[0]);
  TEST_ASSERT_EQ_INT('F', magic[1]);
  TEST_ASSERT_EQ_INT('I', magic[2]);
  TEST_ASSERT_EQ_INT('H', magic[3]);

  const auto rmeta = max::daemon::read_pkg_metadata_any(out_pkg);
  TEST_ASSERT_TRUE(rmeta.valid);
  TEST_ASSERT_STREQ("Test Game", rmeta.title.c_str());
  TEST_ASSERT_STREQ("PPSA01234", rmeta.title_id.c_str());
  TEST_ASSERT_STREQ("UP0001-PPSA01234_00-TESTGAME00000001",
                    rmeta.content_id.c_str());
  std::vector<uint8_t> icon_out;
  TEST_ASSERT_TRUE(max::daemon::extract_pkg_icon_png(out_pkg, icon_out));
  TEST_ASSERT_EQ_U64(sizeof(kTinyPng), icon_out.size());
  TEST_ASSERT_EQ_INT(0, std::memcmp(icon_out.data(), kTinyPng, sizeof(kTinyPng)));

  (void)::unlink(out_pkg.c_str());
  (void)::unlink((src + "/eboot.bin").c_str());
  (void)::unlink((sce + "/icon0.png").c_str());
  (void)::unlink((sce + "/param.json").c_str());
  (void)::rmdir(sce.c_str());
  (void)::rmdir(src.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

} // namespace

extern "C" int test_pkg_installer_suite(void) {
  int fails = 0;
  fails += max_test_run("pkg_installer.rejects_unsafe_and_missing_paths",
                        test_rejects_unsafe_and_missing_paths);
  fails += max_test_run("pkg_installer.base_game_already_installed_and_force",
                        test_base_game_already_installed_and_force);
  fails += max_test_run("pkg_installer.patch_and_dlc_allowed_when_base_installed",
                        test_patch_and_dlc_allowed_when_base_installed);
  fails += max_test_run("pkg_installer.http_uri_and_fallback_order",
                        test_http_uri_and_fallback_order);
  fails += max_test_run("pkg_installer.local_symlink_canonicalization_and_fallback",
                        test_local_symlink_canonicalization_and_fallback);
  fails += max_test_run("pkg_installer.rejects_truncated_pkg_and_addon_filename",
                        test_rejects_truncated_pkg_and_addon_filename);
  fails += max_test_run("pkg_installer.ps5_pkg_builder_crypto_and_roundtrip",
                        test_ps5_pkg_builder_crypto_and_roundtrip);
  return fails;
}
