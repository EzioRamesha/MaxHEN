/* Host tests for the deep daemon PkgInstaller module. */
#include "test_harness.h"

#include "daemon_pkg_installer.hpp"
#include "fs_store.hpp"
#include "pkg_meta_reader.hpp"
#include "ps5_dds_encoder.hpp"
#include "ps5_image_reader.hpp"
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
      "\"sdkVersion\":\"05.00.00.00\",\"requiredSystemSoftwareVersion\":\"0x04500000\","
      "\"localizedParameters\":{\"en-US\":{\"titleName\":\"Test Game\"}}}";
  const auto pmeta = max::daemon::parse_param_json_bytes(
      reinterpret_cast<const uint8_t *>(kParamJson), sizeof(kParamJson) - 1);
  TEST_ASSERT_TRUE(pmeta.valid);
  TEST_ASSERT_STREQ("PPSA01234", pmeta.title_id.c_str());
  TEST_ASSERT_STREQ("Test Game", pmeta.title.c_str());
  TEST_ASSERT_STREQ("01.000.000", pmeta.version.c_str());
  TEST_ASSERT_STREQ("05.00.00.00", pmeta.sdk_version.c_str());
  TEST_ASSERT_STREQ("4.50", pmeta.required_fw.c_str());

  static constexpr const char kParamJson64[] =
      "{\"titleId\":\"PPSA04021\",\"sdkVersion\":\"0x1300000000000000\","
      "\"requiredSystemSoftwareVersion\":\"0x1300000000000000\"}";
  const auto pmeta64 = max::daemon::parse_param_json_bytes(
      reinterpret_cast<const uint8_t *>(kParamJson64),
      sizeof(kParamJson64) - 1);
  TEST_ASSERT_TRUE(pmeta64.valid);
  TEST_ASSERT_STREQ("13.00", pmeta64.sdk_version.c_str());
  TEST_ASSERT_STREQ("13.00", pmeta64.required_fw.c_str());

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

  const auto insp_meta = max::daemon::ps5_pkg::inspect_ps5_build_source(
      game_dir, root + "/out.pkg", "/data/MaxHEN");
  TEST_ASSERT_TRUE(insp_meta.ok);
  TEST_ASSERT_STREQ("05.00.00.00", insp_meta.sdk_version.c_str());
  TEST_ASSERT_STREQ("4.50", insp_meta.required_fw.c_str());
  const std::string custom_stage =
      max::daemon::ps5_pkg::select_cross_drive_stage_dir(
          game_dir, root + "/out.pkg", "/tmp/custom_stage", 0);
  TEST_ASSERT_STREQ("/tmp/custom_stage", custom_stage.c_str());
  TEST_ASSERT_TRUE(
      !max::daemon::ps5_pkg::select_cross_drive_stage_dir(
           game_dir, root + "/out.pkg", "", 0)
           .empty());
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

int test_ps5_image_reader_exfat_ufs2_pfsc(void) {
  const std::string root = make_temp_dir();
  const std::string exfat_path = root + "/test.exfat";
  const std::string ufs2_path = root + "/test.ffpkg";
  const std::string pfsc_path = root + "/test.ffpfsc";
  const std::string out_dir = root + "/extracted";
  const std::string out_pkg = root + "/from_img.pkg";

  static constexpr const char kParamJson[] =
      "{\"titleId\":\"PPSA09999\",\"contentId\":\"UP0001-PPSA09999_00-IMG2PKGTEST00001\","
      "\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":\"gd\","
      "\"localizedParameters\":{\"en-US\":{\"titleName\":\"Img Game\"}}}";
  const size_t pjson_len = sizeof(kParamJson) - 1;

  // Build minimal valid 512B/sector, 4KB/cluster exFAT image:
  // Cluster 2: root dir -> dir "sce_sys" (cluster 3)
  // Cluster 3: sce_sys dir -> file "param.json" (cluster 4)
  {
    std::vector<uint8_t> img(128u * 512u + 8u * 4096u, 0);
    auto wr16 = [&](size_t off, uint16_t v) {
      img[off] = static_cast<uint8_t>(v);
      img[off + 1] = static_cast<uint8_t>(v >> 8);
    };
    auto wr32 = [&](size_t off, uint32_t v) {
      wr16(off, static_cast<uint16_t>(v));
      wr16(off + 2, static_cast<uint16_t>(v >> 16));
    };
    auto wr64 = [&](size_t off, uint64_t v) {
      wr32(off, static_cast<uint32_t>(v));
      wr32(off + 4, static_cast<uint32_t>(v >> 32));
    };
    std::memcpy(img.data() + 3, "EXFAT   ", 8);
    wr32(0x50, 64);  // fat_offset sectors
    wr32(0x54, 16);  // fat_length sectors
    wr32(0x58, 128); // heap_offset sectors
    wr32(0x5C, 8);   // cluster_count
    wr32(0x60, 2);   // root_cluster
    img[0x6C] = 9;   // 512 B/sector
    img[0x6D] = 3;   // 8 sectors/cluster = 4096 B
    wr16(0x1FE, 0xAA55u);
    const size_t fat_off = 64u * 512u;
    for (uint32_t c = 2; c <= 5; ++c)
      wr32(fat_off + c * 4u, 0xFFFFFFFFu);

    auto write_exfat_entry = [&](size_t off, const char *name, bool is_dir,
                                 uint32_t clu, uint64_t sz) {
      const size_t nlen = std::strlen(name);
      img[off] = 0x85u;
      img[off + 1] = 2u;
      wr16(off + 4, is_dir ? 0x10u : 0x20u);
      img[off + 32] = 0xC0u;
      img[off + 35] = static_cast<uint8_t>(nlen);
      wr32(off + 32 + 0x14, clu);
      wr64(off + 32 + 0x18, sz);
      img[off + 64] = 0xC1u;
      for (size_t i = 0; i < nlen; ++i)
        wr16(off + 66 + i * 2, static_cast<uint8_t>(name[i]));
    };
    const size_t heap_off = 128u * 512u;
    write_exfat_entry(heap_off + 0 * 4096u, "sce_sys", true, 3, 96);
    static constexpr uint8_t kEboot[8] = {0x7F, 'E', 'L', 'F', 2, 1, 1, 0};
    write_exfat_entry(heap_off + 96, "eboot.bin", false, 5, sizeof(kEboot));
    write_exfat_entry(heap_off + 1 * 4096u, "param.json", false, 4, pjson_len);
    std::memcpy(img.data() + heap_off + 2 * 4096u, kParamJson, pjson_len);
    std::memcpy(img.data() + heap_off + 3 * 4096u, kEboot, sizeof(kEboot));

    FILE *f = std::fopen(exfat_path.c_str(), "wb");
    TEST_ASSERT_TRUE(f != nullptr);
    TEST_ASSERT_EQ_U64(img.size(), std::fwrite(img.data(), 1, img.size(), f));
    std::fclose(f);
  }

  TEST_ASSERT_EQ_INT(static_cast<int>(max::daemon::ps5_pkg::Ps5ImageFormat::Exfat),
                     static_cast<int>(max::daemon::ps5_pkg::detect_ps5_image_format(exfat_path)));
  const auto insp = max::daemon::ps5_pkg::inspect_ps5_image(exfat_path);
  TEST_ASSERT_TRUE(insp.ok);
  TEST_ASSERT_STREQ("Img Game", insp.meta.title.c_str());
  TEST_ASSERT_STREQ("PPSA09999", insp.meta.title_id.c_str());

  std::atomic<bool> cancel{false};
  std::string ex_err;
  TEST_ASSERT_TRUE(max::daemon::ps5_pkg::extract_ps5_image_to_dir(
      exfat_path, out_dir, nullptr, cancel, ex_err));
  max::daemon::ps5_pkg::Ps5PkgBuildOptions bopts{};
  bopts.source_dir = out_dir;
  bopts.output_path = out_pkg;
  bopts.deterministic_zero_seed = true;
  const auto bres = max::daemon::ps5_pkg::build_ps5_fpkg(bopts, nullptr, cancel);
  TEST_ASSERT_TRUE(bres.ok);
  const auto rmeta = max::daemon::read_pkg_metadata_any(out_pkg);
  TEST_ASSERT_TRUE(rmeta.valid);
  TEST_ASSERT_STREQ("Img Game", rmeta.title.c_str());

  // Full synthetic UFS2 inspection + icon extraction + extract + FPKG round-trip
  {
    const std::string u2_dir = root + "/u2_out";
    const std::string u2_pkg = root + "/u2.pkg";
    const std::string param_json =
        "{\"titleId\":\"PPSA00001\",\"contentId\":\"UP0001-PPSA00001_00-UFS2PKGTEST00001\","
        "\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":\"gd\","
        "\"localizedParameters\":{\"en-US\":{\"titleName\":\"UFS2 Game\"}}}";
    const std::string eboot_data = "ELF_UFS2_TEST";
    const std::vector<uint8_t> icon_png = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};

    constexpr uint32_t kFsize = 4096u;
    constexpr uint32_t kIblkno = 24u;
    std::vector<uint8_t> u2(64u * kFsize, 0);
    auto wr32 = [&](size_t off, uint32_t v) { std::memcpy(u2.data() + off, &v, 4); };
    auto wr64 = [&](size_t off, uint64_t v) { std::memcpy(u2.data() + off, &v, 8); };
    auto wr16 = [&](size_t off, uint16_t v) { std::memcpy(u2.data() + off, &v, 2); };

    // UFS2 superblock at 65536
    wr32(65536u + 0x10u, kIblkno);
    wr32(65536u + 0x2Cu, kFsize);
    wr32(65536u + 0x30u, kFsize);
    wr32(65536u + 0x40u, 256u);
    wr32(65536u + 0x44u, 32u);
    wr32(65536u + 0x48u, 1u);
    wr32(65536u + 0x55Cu, 0x19540119u);

    auto write_dirent = [&](size_t &pos, uint32_t ino, uint8_t ftype, const char *name) {
      const uint8_t nlen = static_cast<uint8_t>(std::strlen(name));
      const uint16_t reclen = static_cast<uint16_t>((8u + nlen + 3u) & ~3u);
      wr32(pos, ino);
      wr16(pos + 4, reclen);
      u2[pos + 6] = ftype;
      u2[pos + 7] = nlen;
      std::memcpy(u2.data() + pos + 8, name, nlen);
      pos += reclen;
    };

    const size_t root_blk = 30u * kFsize;
    size_t rpos = root_blk;
    write_dirent(rpos, 3, 4, "sce_sys");
    write_dirent(rpos, 4, 8, "eboot.bin");
    const uint64_t root_sz = rpos - root_blk;

    const size_t sys_blk = 31u * kFsize;
    size_t spos = sys_blk;
    write_dirent(spos, 5, 8, "param.json");
    write_dirent(spos, 6, 8, "icon0.png");
    const uint64_t sys_sz = spos - sys_blk;

    std::memcpy(u2.data() + 32u * kFsize, eboot_data.data(), eboot_data.size());
    std::memcpy(u2.data() + 33u * kFsize, param_json.data(), param_json.size());
    std::memcpy(u2.data() + 34u * kFsize, icon_png.data(), icon_png.size());

    auto write_inode = [&](uint32_t ino, uint16_t mode, uint64_t sz, uint64_t frag) {
      const size_t off = kIblkno * kFsize + ino * 256u;
      wr16(off, mode);
      wr64(off + 0x10u, sz);
      wr64(off + 0x70u, frag);
    };
    write_inode(2, 0x41EDu, root_sz, 30);
    write_inode(3, 0x41EDu, sys_sz, 31);
    write_inode(4, 0x81A4u, eboot_data.size(), 32);
    write_inode(5, 0x81A4u, param_json.size(), 33);
    write_inode(6, 0x81A4u, icon_png.size(), 34);

    FILE *f = std::fopen(ufs2_path.c_str(), "wb");
    TEST_ASSERT_TRUE(f != nullptr);
    TEST_ASSERT_EQ_U64(u2.size(), std::fwrite(u2.data(), 1, u2.size(), f));
    std::fclose(f);

    TEST_ASSERT_EQ_INT(static_cast<int>(max::daemon::ps5_pkg::Ps5ImageFormat::Ufs2),
                       static_cast<int>(max::daemon::ps5_pkg::detect_ps5_image_format(ufs2_path)));
    const auto uinsp = max::daemon::ps5_pkg::inspect_ps5_image(ufs2_path);
    TEST_ASSERT_TRUE(uinsp.ok);
    TEST_ASSERT_STREQ("UFS2 Game", uinsp.meta.title.c_str());
    TEST_ASSERT_STREQ("PPSA00001", uinsp.meta.title_id.c_str());
    TEST_ASSERT_TRUE(uinsp.has_icon);

    std::vector<uint8_t> got_icon;
    TEST_ASSERT_TRUE(max::daemon::ps5_pkg::extract_ps5_image_icon_png(ufs2_path, got_icon));
    TEST_ASSERT_EQ_U64(icon_png.size(), got_icon.size());
    TEST_ASSERT_TRUE(std::memcmp(got_icon.data(), icon_png.data(), icon_png.size()) == 0);

    std::string uerr;
    TEST_ASSERT_TRUE(max::daemon::ps5_pkg::extract_ps5_image_to_dir(
        ufs2_path, u2_dir, nullptr, cancel, uerr));
    max::daemon::ps5_pkg::Ps5PkgBuildOptions uopts{};
    uopts.source_dir = u2_dir;
    uopts.output_path = u2_pkg;
    uopts.deterministic_zero_seed = true;
    const auto ures = max::daemon::ps5_pkg::build_ps5_fpkg(uopts, nullptr, cancel);
    TEST_ASSERT_TRUE(ures.ok);
    const auto umeta = max::daemon::read_pkg_metadata_any(u2_pkg);
    TEST_ASSERT_TRUE(umeta.valid);
    TEST_ASSERT_STREQ("UFS2 Game", umeta.title.c_str());

    (void)::unlink(u2_pkg.c_str());
    (void)::unlink((u2_dir + "/eboot.bin").c_str());
    (void)::unlink((u2_dir + "/sce_sys/param.json").c_str());
    (void)::unlink((u2_dir + "/sce_sys/icon0.png").c_str());
    (void)::rmdir((u2_dir + "/sce_sys").c_str());
    (void)::rmdir(u2_dir.c_str());
  }

  // Full synthetic FFPFSC (unsigned PFS + PFSC wrapping the exFAT image) round-trip
  {
    const std::string pf_dir = root + "/pf_out";
    const std::string pf_pkg = root + "/pf.pkg";
    std::vector<uint8_t> exbytes;
    FILE *ef = std::fopen(exfat_path.c_str(), "rb");
    TEST_ASSERT_TRUE(ef != nullptr);
    std::fseek(ef, 0, SEEK_END);
    const long esz = std::ftell(ef);
    std::fseek(ef, 0, SEEK_SET);
    exbytes.resize(static_cast<size_t>(esz));
    TEST_ASSERT_EQ_U64(exbytes.size(), std::fread(exbytes.data(), 1, exbytes.size(), ef));
    std::fclose(ef);

    constexpr uint32_t kPfsBlk = 0x10000u;
    const size_t nblocks = (exbytes.size() + kPfsBlk - 1u) / kPfsBlk;
    const uint64_t logical_len = static_cast<uint64_t>(nblocks) * kPfsBlk;
    const uint64_t pfsc_len = kPfsBlk + logical_len; // header+tbl in block 0, data at +0x10000
    const size_t base_off = 2u * kPfsBlk;
    std::vector<uint8_t> pf(base_off + static_cast<size_t>(pfsc_len), 0);
    auto wr32 = [&](size_t off, uint32_t v) { std::memcpy(pf.data() + off, &v, 4); };
    auto wr64 = [&](size_t off, uint64_t v) { std::memcpy(pf.data() + off, &v, 8); };

    // Unsigned PFS superblock at 0
    wr64(0x08u, 20130315ULL);
    wr32(0x20u, kPfsBlk);
    // DinodeS32 #3 in block 1
    const size_t di3 = kPfsBlk + 3u * 0x2C8u;
    wr64(di3 + 0x08u, pfsc_len);
    wr64(di3 + 0x10u, pfsc_len);
    wr32(di3 + 0x6Cu + 32u, 2u);

    // PFSC header at base_off
    wr32(base_off + 0x00u, 0x43534650u); // "PFSC"
    wr32(base_off + 0x04u, 0u);
    wr32(base_off + 0x08u, 6u);
    wr32(base_off + 0x0Cu, kPfsBlk);
    wr64(base_off + 0x18u, 0x1000u);
    wr64(base_off + 0x20u, kPfsBlk);
    wr64(base_off + 0x28u, logical_len);
    for (size_t i = 0; i <= nblocks; ++i)
      wr64(base_off + 0x1000u + i * 8u, kPfsBlk + static_cast<uint64_t>(i) * kPfsBlk);
    std::memcpy(pf.data() + base_off + kPfsBlk, exbytes.data(), exbytes.size());

    FILE *f = std::fopen(pfsc_path.c_str(), "wb");
    TEST_ASSERT_TRUE(f != nullptr);
    TEST_ASSERT_EQ_U64(pf.size(), std::fwrite(pf.data(), 1, pf.size(), f));
    std::fclose(f);

    TEST_ASSERT_EQ_INT(static_cast<int>(max::daemon::ps5_pkg::Ps5ImageFormat::Pfs),
                       static_cast<int>(max::daemon::ps5_pkg::detect_ps5_image_format(pfsc_path)));
    const auto pinsp = max::daemon::ps5_pkg::inspect_ps5_image(pfsc_path);
    TEST_ASSERT_TRUE(pinsp.ok);
    TEST_ASSERT_STREQ("Img Game", pinsp.meta.title.c_str());
    TEST_ASSERT_STREQ("PPSA09999", pinsp.meta.title_id.c_str());

    std::string perr;
    TEST_ASSERT_TRUE(max::daemon::ps5_pkg::extract_ps5_image_to_dir(
        pfsc_path, pf_dir, nullptr, cancel, perr));
    max::daemon::ps5_pkg::Ps5PkgBuildOptions popts{};
    popts.source_dir = pf_dir;
    popts.output_path = pf_pkg;
    popts.deterministic_zero_seed = true;
    const auto pres = max::daemon::ps5_pkg::build_ps5_fpkg(popts, nullptr, cancel);
    TEST_ASSERT_TRUE(pres.ok);
    const auto pmeta = max::daemon::read_pkg_metadata_any(pf_pkg);
    TEST_ASSERT_TRUE(pmeta.valid);
    TEST_ASSERT_STREQ("Img Game", pmeta.title.c_str());

    (void)::unlink(pf_pkg.c_str());
    (void)::unlink((pf_dir + "/eboot.bin").c_str());
    (void)::unlink((pf_dir + "/sce_sys/param.json").c_str());
    (void)::rmdir((pf_dir + "/sce_sys").c_str());
    (void)::rmdir(pf_dir.c_str());
  }

  // Zero-temp direct image-to-PKG streaming tests (exFAT, UFS2, FFPFSC)
  for (const auto &pair : std::vector<std::pair<std::string, const char *>>{
           {exfat_path, "Img Game"},
           {ufs2_path, "UFS2 Game"},
           {pfsc_path, "Img Game"}}) {
    const std::string zpkg = root + "/direct.pkg";
    max::daemon::ps5_pkg::Ps5PkgBuildOptions zopts{};
    zopts.source_dir = pair.first;
    zopts.output_path = zpkg;
    zopts.deterministic_zero_seed = true;
    const auto zres = max::daemon::ps5_pkg::build_ps5_fpkg(zopts, nullptr, cancel);
    TEST_ASSERT_TRUE(zres.ok);
    const auto zmeta = max::daemon::read_pkg_metadata_any(zpkg);
    TEST_ASSERT_TRUE(zmeta.valid);
    TEST_ASSERT_STREQ(pair.second, zmeta.title.c_str());
    (void)::unlink(zpkg.c_str());
  }

  (void)::unlink(out_pkg.c_str());
  (void)::unlink((out_dir + "/eboot.bin").c_str());
  (void)::unlink((out_dir + "/sce_sys/param.json").c_str());
  (void)::rmdir((out_dir + "/sce_sys").c_str());
  (void)::rmdir(out_dir.c_str());
  (void)::unlink(pfsc_path.c_str());
  (void)::unlink(ufs2_path.c_str());
  (void)::unlink(exfat_path.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

int test_ps5_dds_encoder_and_ultrapack_rules(void) {
  // 1. Direct RGBA -> BC7 DDS encoding check
  {
    std::vector<uint8_t> rgba(4u * 4u * 4u, 0x80u);
    std::vector<uint8_t> dds;
    TEST_ASSERT_TRUE(max::daemon::ps5_pkg::encode_rgba_to_dds(rgba.data(), 4, 4, dds));
    TEST_ASSERT_EQ_U64(148u + 16u, dds.size());
    TEST_ASSERT_TRUE(std::memcmp(dds.data(), "DDS ", 4) == 0);
    TEST_ASSERT_TRUE(std::memcmp(dds.data() + 84, "DX10", 4) == 0);
    uint32_t dxgi = 0;
    std::memcpy(&dxgi, dds.data() + 128, 4);
    TEST_ASSERT_EQ_INT(98, static_cast<int>(dxgi)); // DXGI_FORMAT_BC7_UNORM
  }

  // 2. Valid 1x1 RGBA PNG -> BC7 DDS + FPKG auto-DDS + FsJunk skip + pfs-version.dat
  const std::vector<uint8_t> kPng1x1 = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, // PNG sig
      0x00, 0x00, 0x00, 0x0D, 'I',  'H',  'D',  'R',  // IHDR len=13
      0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, // 1x1
      0x08, 0x06, 0x00, 0x00, 0x00,                   // 8-bit RGBA
      0x1F, 0x15, 0xC4, 0x89,                         // CRC
      0x00, 0x00, 0x00, 0x10, 'I',  'D',  'A',  'T',  // IDAT len=16
      0x78, 0x01, 0x01, 0x05, 0x00, 0xFA, 0xFF,       // zlib stored block
      0x00, 0xFF, 0x00, 0x00, 0xFF,                   // filter=0, RGBA=(255,0,0,255)
      0x05, 0x00, 0x01, 0xFF,                         // Adler-32
      0x00, 0x00, 0x00, 0x00,                         // dummy CRC (unused by decoder)
      0x00, 0x00, 0x00, 0x00, 'I',  'E',  'N',  'D',  // IEND
      0xAE, 0x42, 0x60, 0x82,
  };
  {
    std::vector<uint8_t> dds;
    std::string err;
    TEST_ASSERT_TRUE(max::daemon::ps5_pkg::encode_png_to_dds(
        kPng1x1.data(), kPng1x1.size(), dds, err));
    TEST_ASSERT_EQ_U64(148u + 16u, dds.size());
  }

  const std::string root = "/tmp/maxhen_ultrapack_test";
  const std::string sys_dir = root + "/sce_sys";
  const std::string out_pkg = "/tmp/maxhen_ultrapack_test.pkg";
  (void)::mkdir(root.c_str(), 0755);
  (void)::mkdir(sys_dir.c_str(), 0755);

  auto write_bytes = [](const std::string &p, const void *d, size_t n) {
    FILE *f = std::fopen(p.c_str(), "wb");
    if (!f)
      return false;
    const size_t w = std::fwrite(d, 1, n, f);
    std::fclose(f);
    return w == n;
  };
  static constexpr const char kParam[] =
      "{\"titleId\":\"PPSA08888\",\"contentId\":\"UP0001-PPSA08888_00-ULTRAPACKTEST001\","
      "\"contentVersion\":\"02.100.000\",\"applicationCategoryType\":\"gd\","
      "\"localizedParameters\":{\"en-US\":{\"titleName\":\"UltraPack Test\"}}}";
  TEST_ASSERT_TRUE(write_bytes(sys_dir + "/param.json", kParam, sizeof(kParam) - 1));
  TEST_ASSERT_TRUE(write_bytes(sys_dir + "/icon0.png", kPng1x1.data(), kPng1x1.size()));
  TEST_ASSERT_TRUE(write_bytes(root + "/eboot.bin", "SELF", 4));
  TEST_ASSERT_TRUE(write_bytes(root + "/._eboot.bin", "JUNK", 4));
  TEST_ASSERT_TRUE(write_bytes(root + "/.DS_Store", "JUNK", 4));

  max::daemon::ps5_pkg::Ps5PkgBuildOptions opts{};
  opts.source_dir = root;
  opts.output_path = out_pkg;
  opts.deterministic_zero_seed = true;
  std::atomic<bool> cancel{false};
  const auto bres = max::daemon::ps5_pkg::build_ps5_fpkg(opts, nullptr, cancel);
  TEST_ASSERT_TRUE(bres.ok);

  const auto meta = max::daemon::read_pkg_metadata_any(out_pkg);
  TEST_ASSERT_TRUE(meta.valid);
  TEST_ASSERT_STREQ("UltraPack Test", meta.title.c_str());

  // Verify icon0.dds (entry id 0x1280) was auto-generated and written into CNT
  bool found_icon0_dds = false;
  FILE *pf = std::fopen(out_pkg.c_str(), "rb");
  TEST_ASSERT_TRUE(pf != nullptr);
  uint8_t fih[0x100]{};
  TEST_ASSERT_EQ_U64(sizeof(fih), std::fread(fih, 1, sizeof(fih), pf));
  uint64_t cnt_start = 0;
  std::memcpy(&cnt_start, fih + 0x58, 8);
  std::fseek(pf, static_cast<long>(cnt_start), SEEK_SET);
  uint8_t hdr[0x100]{};
  TEST_ASSERT_EQ_U64(sizeof(hdr), std::fread(hdr, 1, sizeof(hdr), pf));
  auto be32 = [](const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | uint32_t(p[3]);
  };
  const uint32_t entry_count = be32(hdr + 0x10);
  const uint32_t table_off = be32(hdr + 0x18);
  std::fseek(pf, static_cast<long>(cnt_start + table_off), SEEK_SET);
  for (uint32_t i = 0; i < entry_count; ++i) {
    uint8_t ent[32]{};
    TEST_ASSERT_EQ_U64(32u, std::fread(ent, 1, 32u, pf));
    if (be32(ent) == 0x1280u && be32(ent + 0x14) == 148u + 16u) {
      found_icon0_dds = true;
      break;
    }
  }
  std::fclose(pf);
  TEST_ASSERT_TRUE(found_icon0_dds);

  (void)::unlink(out_pkg.c_str());
  (void)::unlink((root + "/.DS_Store").c_str());
  (void)::unlink((root + "/._eboot.bin").c_str());
  (void)::unlink((root + "/eboot.bin").c_str());
  (void)::unlink((sys_dir + "/icon0.png").c_str());
  (void)::unlink((sys_dir + "/param.json").c_str());
  (void)::rmdir(sys_dir.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

int test_ps5_pkg_builder_v2_fself_keystone_ublock(void) {
  // 1. Slicing-by-8 CRC32C standard test vector ("123456789" -> 0xE3069283)
  {
    static constexpr uint8_t kVec[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    TEST_ASSERT_EQ_U64(0xE3069283u, max::daemon::ps5_pkg::crc32c(kVec, 9));
  }

  // 2. Raw 64-bit ELF -> FSELF, auto-keystone, title/version override, >32 files ublock padding
  const std::string root = "/tmp/maxhen_builder_v2_test";
  const std::string sys_dir = root + "/sce_sys";
  const std::string out_pkg = "/tmp/maxhen_builder_v2_test.pkg";
  (void)::mkdir(root.c_str(), 0755);
  (void)::mkdir(sys_dir.c_str(), 0755);

  auto write_bytes = [](const std::string &p, const void *d, size_t n) {
    FILE *f = std::fopen(p.c_str(), "wb");
    if (!f)
      return false;
    const size_t w = std::fwrite(d, 1, n, f);
    std::fclose(f);
    return w == n;
  };
  static constexpr const char kParam[] =
      "{\"titleId\":\"PPSA07777\",\"contentId\":\"UP0001-PPSA07777_00-V2BUILDERTEST001\","
      "\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":\"gd\","
      "\"localizedParameters\":{\"en-US\":{\"titleName\":\"Orig Title\"}}}";
  TEST_ASSERT_TRUE(write_bytes(sys_dir + "/param.json", kParam, sizeof(kParam) - 1));

  // Minimal valid 64-bit ELF with 1 PT_LOAD segment
  std::vector<uint8_t> elf(256, 0);
  elf[0] = 0x7F; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
  elf[4] = 2; elf[5] = 1; elf[6] = 1; // 64-bit LSB
  elf[16] = 2; // ET_EXEC
  elf[18] = 0x3E; // EM_X86_64
  elf[32] = 64; // e_phoff = 64
  elf[54] = 56; // e_phentsize = 56
  elf[56] = 1;  // e_phnum = 1
  elf[64] = 1;  // PT_LOAD
  elf[64 + 8] = 128; // p_offset = 128
  elf[64 + 32] = 64; // p_filesz = 64
  elf[128] = 0xC3; // ret
  TEST_ASSERT_TRUE(write_bytes(root + "/eboot.bin", elf.data(), elf.size()));

  // Create 40 small data files (> 32 per 256KB ublock limit)
  for (int i = 0; i < 40; ++i) {
    char name[64];
    std::snprintf(name, sizeof(name), "/data_%02d.bin", i);
    TEST_ASSERT_TRUE(write_bytes(root + name, "DATA", 4));
  }

  max::daemon::ps5_pkg::Ps5PkgBuildOptions opts{};
  opts.source_dir = root;
  opts.output_path = out_pkg;
  opts.title_override = "Overridden Game";
  opts.version_override = "03.210.000";
  opts.auto_sign_elf = true;
  opts.auto_keystone = true;
  opts.deterministic_zero_seed = true;
  std::atomic<bool> cancel{false};
  const auto bres = max::daemon::ps5_pkg::build_ps5_fpkg(opts, nullptr, cancel);
  TEST_ASSERT_TRUE(bres.ok);

  const auto meta = max::daemon::read_pkg_metadata_any(out_pkg);
  TEST_ASSERT_TRUE(meta.valid);
  TEST_ASSERT_STREQ("Overridden Game", meta.title.c_str());
  TEST_ASSERT_STREQ("03.210.000", meta.version.c_str());

  // Verify license.dat (0x0400, 0x400 bytes) & playgo-scenario.json (0x3000) in CNT
  {
    bool found_lic = false, found_scen = false;
    FILE *pf = std::fopen(out_pkg.c_str(), "rb");
    TEST_ASSERT_TRUE(pf != nullptr);
    uint8_t fih[0x100]{};
    TEST_ASSERT_EQ_U64(sizeof(fih), std::fread(fih, 1, sizeof(fih), pf));
    uint64_t cnt_start = 0;
    std::memcpy(&cnt_start, fih + 0x58, 8);
    std::fseek(pf, static_cast<long>(cnt_start), SEEK_SET);
    uint8_t hdr[0x100]{};
    TEST_ASSERT_EQ_U64(sizeof(hdr), std::fread(hdr, 1, sizeof(hdr), pf));
    auto be32 = [](const uint8_t *p) {
      return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
             (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    };
    const uint32_t entry_count = be32(hdr + 0x10);
    const uint32_t table_off = be32(hdr + 0x18);
    std::fseek(pf, static_cast<long>(cnt_start + table_off), SEEK_SET);
    for (uint32_t i = 0; i < entry_count; ++i) {
      uint8_t ent[32]{};
      TEST_ASSERT_EQ_U64(32u, std::fread(ent, 1, 32u, pf));
      const uint32_t eid = be32(ent);
      const uint32_t esz = be32(ent + 0x14);
      if (eid == 0x0400u && esz == 0x400u)
        found_lic = true;
      if (eid == 0x3000u && esz > 0)
        found_scen = true;
    }
    std::fclose(pf);
    TEST_ASSERT_TRUE(found_lic);
    TEST_ASSERT_TRUE(found_scen);
  }

  // Verify source eboot.bin on disk was NOT mutated
  FILE *ef = std::fopen((root + "/eboot.bin").c_str(), "rb");
  TEST_ASSERT_TRUE(ef != nullptr);
  uint8_t em[4]{};
  TEST_ASSERT_EQ_U64(4u, std::fread(em, 1, 4u, ef));
  std::fclose(ef);
  TEST_ASSERT_EQ_INT(0x7F, em[0]);

  // Verify existing playgo-chunk.dat (plgx) mchunk_attrs patching
  {
    std::vector<uint8_t> pg(0x1A0u, 0);
    std::memcpy(pg.data(), "plgx", 4);
    auto wr32 = [&](size_t off, uint32_t v) { std::memcpy(pg.data() + off, &v, 4); };
    wr32(0xD8, 0x140);
    wr32(0xDC, 0x20);
    wr32(0x148, 0xDEADBEEFu);
    TEST_ASSERT_TRUE(write_bytes(sys_dir + "/playgo-chunk.dat", pg.data(), pg.size()));
    const std::string pg_pkg = "/tmp/maxhen_builder_pg_test.pkg";
    opts.output_path = pg_pkg;
    const auto pgres = max::daemon::ps5_pkg::build_ps5_fpkg(opts, nullptr, cancel);
    TEST_ASSERT_TRUE(pgres.ok);
    FILE *pf = std::fopen(pg_pkg.c_str(), "rb");
    TEST_ASSERT_TRUE(pf != nullptr);
    uint8_t fih[0x100]{};
    TEST_ASSERT_EQ_U64(sizeof(fih), std::fread(fih, 1, sizeof(fih), pf));
    uint64_t cnt_start = 0;
    std::memcpy(&cnt_start, fih + 0x58, 8);
    std::fseek(pf, static_cast<long>(cnt_start), SEEK_SET);
    uint8_t hdr[0x100]{};
    TEST_ASSERT_EQ_U64(sizeof(hdr), std::fread(hdr, 1, sizeof(hdr), pf));
    auto be32 = [](const uint8_t *p) {
      return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
             (uint32_t(p[2]) << 8) | uint32_t(p[3]);
    };
    const uint32_t entry_count = be32(hdr + 0x10);
    const uint32_t table_off = be32(hdr + 0x18);
    std::fseek(pf, static_cast<long>(cnt_start + table_off), SEEK_SET);
    uint32_t pg_off = 0, pg_sz = 0;
    for (uint32_t i = 0; i < entry_count; ++i) {
      uint8_t ent[32]{};
      TEST_ASSERT_EQ_U64(32u, std::fread(ent, 1, 32u, pf));
      if (be32(ent) == 0x1001u) {
        pg_off = be32(ent + 0x10);
        pg_sz = be32(ent + 0x14);
        break;
      }
    }
    TEST_ASSERT_EQ_U64(0x1A0u, pg_sz);
    std::vector<uint8_t> got_pg(pg_sz, 0);
    std::fseek(pf, static_cast<long>(cnt_start + pg_off), SEEK_SET);
    TEST_ASSERT_EQ_U64(pg_sz, std::fread(got_pg.data(), 1, pg_sz, pf));
    std::fclose(pf);
    uint64_t patched_sz = 0;
    std::memcpy(&patched_sz, got_pg.data() + 0x148, 8);
    TEST_ASSERT_TRUE(patched_sz != 0xDEADBEEFULL && patched_sz > 0);
    (void)::unlink(pg_pkg.c_str());
    (void)::unlink((sys_dir + "/playgo-chunk.dat").c_str());
  }

  (void)::unlink(out_pkg.c_str());
  for (int i = 0; i < 40; ++i) {
    char name[64];
    std::snprintf(name, sizeof(name), "/data_%02d.bin", i);
    (void)::unlink((root + name).c_str());
  }
  (void)::unlink((root + "/eboot.bin").c_str());
  (void)::unlink((sys_dir + "/param.json").c_str());
  (void)::rmdir(sys_dir.c_str());
  (void)::rmdir(root.c_str());
  return 0;
}

int test_deep_modules_pkg_meta_builder_and_fs_store(void) {
  // 1. FsStore path protection, byte-range parsing, and optimistic text read/write
  TEST_ASSERT_TRUE(max::daemon::fs_store::is_protected_system_path("/system/priv"));
  TEST_ASSERT_TRUE(!max::daemon::fs_store::is_protected_system_path("/data/MaxHEN/test.txt"));

  const auto r1 = max::daemon::fs_store::parse_http_byte_range("bytes=10-19", 100);
  TEST_ASSERT_TRUE(r1.present && r1.valid);
  TEST_ASSERT_EQ_U64(10, r1.start);
  TEST_ASSERT_EQ_U64(19, r1.end);

  const auto r2 = max::daemon::fs_store::parse_http_byte_range("bytes=-5", 100);
  TEST_ASSERT_TRUE(r2.present && r2.valid);
  TEST_ASSERT_EQ_U64(95, r2.start);
  TEST_ASSERT_EQ_U64(99, r2.end);

  const std::string fs_tmp = "/tmp/maxhen_fs_store_test.txt";
  (void)::unlink(fs_tmp.c_str());
  const auto w1 = max::daemon::fs_store::write_text_file_optimistic(
      fs_tmp, "hello world", "");
  TEST_ASSERT_TRUE(w1.ok);
  const auto rd1 = max::daemon::fs_store::read_text_file(fs_tmp);
  TEST_ASSERT_TRUE(rd1.ok);
  TEST_ASSERT_STREQ("hello world", rd1.content.c_str());
  TEST_ASSERT_STREQ(w1.etag.c_str(), rd1.etag.c_str());

  const auto w_conflict = max::daemon::fs_store::write_text_file_optimistic(
      fs_tmp, "overwrite", "0000000000000000");
  TEST_ASSERT_TRUE(!w_conflict.ok);
  TEST_ASSERT_EQ_INT(409, w_conflict.http_status);
  (void)::unlink(fs_tmp.c_str());

  // 2. Deepened Ps5PkgBuilder inspect + archive-seam build + PkgMeta::inspect_pkg_container
  const std::string arch_stub = "/tmp/maxhen_arch_stub.zip";
  const std::string stage_dir = "/tmp/maxhen_arch_stage";
  const std::string out_pkg = "/tmp/maxhen_arch_out.pkg";
  {
    FILE *af = std::fopen(arch_stub.c_str(), "wb");
    TEST_ASSERT_TRUE(af != nullptr);
    std::fwrite("PK\x03\x04", 1, 4, af);
    std::fclose(af);
  }
  const auto ainsp =
      max::daemon::ps5_pkg::inspect_ps5_build_source(arch_stub, out_pkg, "/tmp");
  TEST_ASSERT_TRUE(ainsp.ok);
  TEST_ASSERT_STREQ("archive", ainsp.format.c_str());

  max::daemon::ps5_pkg::Ps5PkgBuildOptions opts{};
  opts.source_dir = arch_stub;
  opts.output_path = out_pkg;
  opts.stage_dir = stage_dir;
  opts.deterministic_zero_seed = true;
  std::atomic<bool> cancel{false};
  auto stub_extract = [](const std::string &, const std::string &dst,
                         const std::string &, std::string &) -> bool {
    (void)::mkdir(dst.c_str(), 0755);
    const std::string nested = dst + "/NestedGame";
    const std::string sys = nested + "/sce_sys";
    (void)::mkdir(nested.c_str(), 0755);
    (void)::mkdir(sys.c_str(), 0755);
    static constexpr const char kP[] =
        "{\"titleId\":\"PPSA06666\",\"contentId\":\"UP0001-PPSA06666_00-ARCHSTUBTEST0001\","
        "\"contentVersion\":\"01.000.000\",\"applicationCategoryType\":\"gd\","
        "\"localizedParameters\":{\"en-US\":{\"titleName\":\"Archive Game\"}}}";
    FILE *pf = std::fopen((sys + "/param.json").c_str(), "wb");
    std::fwrite(kP, 1, sizeof(kP) - 1, pf);
    std::fclose(pf);
    FILE *ef = std::fopen((nested + "/eboot.bin").c_str(), "wb");
    std::fwrite("SELF", 1, 4, ef);
    std::fclose(ef);
    return true;
  };
  const auto bres = max::daemon::ps5_pkg::build_ps5_fpkg_from_source(
      opts, stub_extract, nullptr, cancel);
  TEST_ASSERT_TRUE(bres.ok);

  const auto cinfo = max::daemon::inspect_pkg_container(out_pkg);
  TEST_ASSERT_TRUE(cinfo.valid);
  TEST_ASSERT_STREQ("Archive Game", cinfo.title.c_str());
  TEST_ASSERT_STREQ("PPSA06666", cinfo.title_id.c_str());
  TEST_ASSERT_TRUE(!cinfo.entries.empty());

  (void)::unlink(out_pkg.c_str());
  (void)::unlink(arch_stub.c_str());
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
  fails += max_test_run("pkg_installer.ps5_image_reader_exfat_ufs2_pfsc",
                        test_ps5_image_reader_exfat_ufs2_pfsc);
  fails += max_test_run("pkg_installer.ps5_dds_encoder_and_ultrapack_rules",
                        test_ps5_dds_encoder_and_ultrapack_rules);
  fails += max_test_run("pkg_installer.ps5_pkg_builder_v2_fself_keystone_ublock",
                        test_ps5_pkg_builder_v2_fself_keystone_ublock);
  fails += max_test_run("pkg_installer.deep_modules_pkg_meta_builder_and_fs_store",
                        test_deep_modules_pkg_meta_builder_and_fs_store);
  return fails;
}
