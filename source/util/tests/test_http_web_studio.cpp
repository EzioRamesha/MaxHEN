/* Host tests for HttpCodec, HttpRouter (duplicate rejection), and PkgMeta. */
#include "test_harness.h"

#include "http_codec.hpp"
#include "http_router.hpp"
#include "pkg_meta_reader.hpp"

#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace max::daemon;
using namespace max::daemon::http;

int test_http_codec_escaping_and_guards(void) {
  const std::string esc = json_escape("a\"b\\c\nd");
  TEST_ASSERT_STREQ("a\\\"b\\\\c\\nd", esc.c_str());

  const std::string enc = url_encode("my game/100%?.pkg");
  const std::string dec = url_decode(enc);
  TEST_ASSERT_STREQ("my game/100%?.pkg", dec.c_str());

  const std::string qp = query_param("a=1&path=%2Fdata%2Ftest.pkg&b=2", "path");
  TEST_ASSERT_STREQ("/data/test.pkg", qp.c_str());

  std::string val;
  TEST_ASSERT_TRUE(
      extract_json_string("{\"path\": \"/data/pkg/a.pkg\", \"ok\": true}",
                          "path", val));
  TEST_ASSERT_STREQ("/data/pkg/a.pkg", val.c_str());

  int64_t iv = 0;
  TEST_ASSERT_TRUE(extract_json_int("{\"interval\": 15}", "interval", iv));
  TEST_ASSERT_EQ_INT(15, static_cast<int>(iv));

  bool bv = false;
  TEST_ASSERT_TRUE(extract_json_bool("{\"force\": true}", "force", bv));
  TEST_ASSERT_TRUE(bv);

  TEST_ASSERT_TRUE(is_safe_abs_path("/data/MaxHEN/pkgs/game.pkg"));
  TEST_ASSERT_TRUE(!is_safe_abs_path("relative/path"));
  TEST_ASSERT_TRUE(!is_safe_abs_path("/data/../etc/passwd"));

  const std::string clean = sanitize_pkg_name("../../evil/My:Game*1");
  TEST_ASSERT_STREQ("My_Game_1.pkg", clean.c_str());

  TEST_ASSERT_TRUE(is_valid_tid("PPSA12345"));
  TEST_ASSERT_TRUE(is_valid_tid("CUSA00001"));
  TEST_ASSERT_TRUE(!is_valid_tid("ppsa12345"));
  TEST_ASSERT_TRUE(!is_valid_tid("PPSA1234"));
  return 0;
}

int test_http_router_dispatch_and_duplicate_rejection(void) {
  HttpRouter router;
  int hits = 0;
  TEST_ASSERT_TRUE(router.register_route(
      "GET", "/api/health", [&](const HttpRequest &) { hits += 1; }));
  // Duplicate registration must be rejected!
  TEST_ASSERT_TRUE(!router.register_route(
      "GET", "/api/health", [&](const HttpRequest &) { hits += 100; }));

  TEST_ASSERT_TRUE(router.register_prefix(
      "GET", "/api/pkg/stream/", [&](const HttpRequest &) { hits += 10; }));
  TEST_ASSERT_TRUE(!router.register_prefix(
      "GET", "/api/pkg/stream/", [&](const HttpRequest &) { hits += 100; }));

  TEST_ASSERT_EQ_U64(1u, router.exact_route_count());
  TEST_ASSERT_EQ_U64(1u, router.prefix_route_count());

  TEST_ASSERT_TRUE(router.dispatch({-1, "GET", "/api/health", "", ""}));
  TEST_ASSERT_TRUE(
      router.dispatch({-1, "GET", "/api/pkg/stream/abc/game.pkg", "", ""}));
  TEST_ASSERT_TRUE(!router.dispatch({-1, "POST", "/api/health", "", ""}));
  TEST_ASSERT_EQ_INT(11, hits);
  return 0;
}

int test_sfo_parser_valid_and_invalid(void) {
  // Invalid magic
  const uint8_t bad[24] = {'B', 'A', 'D', '!'};
  TEST_ASSERT_TRUE(!parse_sfo_bytes(bad, sizeof(bad)).valid);

  // Synthetic minimal PSF with 2 entries: TITLE="Test Game", TITLE_ID="PPSA01234"
  std::vector<uint8_t> buf(256, 0);
  buf[0] = 0x00;
  buf[1] = 'P';
  buf[2] = 'S';
  buf[3] = 'F';
  const uint32_t key_off = 20 + 2 * 16; // 52
  const uint32_t data_off = 128;
  const uint32_t count = 2;
  std::memcpy(buf.data() + 8, &key_off, 4);
  std::memcpy(buf.data() + 12, &data_off, 4);
  std::memcpy(buf.data() + 16, &count, 4);

  // Key table
  std::memcpy(buf.data() + key_off, "TITLE\0TITLE_ID\0", 15);
  // Data table
  std::memcpy(buf.data() + data_off, "Test Game\0", 10);
  std::memcpy(buf.data() + data_off + 16, "PPSA01234\0", 10);

  // Entry 0: TITLE
  uint16_t k0 = 0, fmt = 0x0204;
  uint32_t l0 = 10, o0 = 0;
  std::memcpy(buf.data() + 20, &k0, 2);
  std::memcpy(buf.data() + 22, &fmt, 2);
  std::memcpy(buf.data() + 24, &l0, 4);
  std::memcpy(buf.data() + 32, &o0, 4);

  // Entry 1: TITLE_ID
  uint16_t k1 = 6;
  uint32_t l1 = 10, o1 = 16;
  std::memcpy(buf.data() + 36, &k1, 2);
  std::memcpy(buf.data() + 38, &fmt, 2);
  std::memcpy(buf.data() + 40, &l1, 4);
  std::memcpy(buf.data() + 48, &o1, 4);

  const SfoMetadata m = parse_sfo_bytes(buf.data(), buf.size());
  TEST_ASSERT_TRUE(m.valid);
  TEST_ASSERT_STREQ("Test Game", m.title.c_str());
  TEST_ASSERT_STREQ("PPSA01234", m.title_id.c_str());
  return 0;
}

} // namespace

extern "C" int test_http_web_studio_suite(void) {
  int fails = 0;
  fails += max_test_run("http_web_studio.codec_escaping_and_guards",
                        test_http_codec_escaping_and_guards);
  fails += max_test_run("http_web_studio.router_dispatch_and_duplicate_rejection",
                        test_http_router_dispatch_and_duplicate_rejection);
  fails += max_test_run("http_web_studio.sfo_parser_valid_and_invalid",
                        test_sfo_parser_valid_and_invalid);
  return fails;
}
