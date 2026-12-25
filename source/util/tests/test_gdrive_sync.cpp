#include "daemon_gdrive.hpp"
#include "save_data_store.hpp"
#include "test_harness.h"

#include <max/fs.h>
#include <max/tree.h>

#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace max::daemon::gdrive;

class FakeHttpClient final : public HttpClient {
public:
  std::string uploaded_tar;
  std::string last_upload_method;
  std::string last_upload_url;
  std::string last_upload_meta;
  bool simulate_existing_file = false;
  int token_refresh_calls = 0;
  int folder_create_calls = 0;
  int upload_calls = 0;
  int download_calls = 0;

  bool request(const std::string &method, const std::string &url,
               const std::string &bearer, const std::string &content_type,
               const std::string &body, HttpResponse &out) override {
    (void)bearer;
    (void)content_type;
    out = {};
    if (url == "https://oauth2.googleapis.com/token") {
      ++token_refresh_calls;
      out.status = 200;
      out.body = "{\"access_token\":\"tok_fresh\",\"expires_in\":3600}";
      return true;
    }
    if (method == "GET" &&
        url.find("pageSize=1&orderBy=modifiedTime") != std::string::npos) {
      out.status = 200;
      out.body = simulate_existing_file
                     ? "{\"files\":[{\"id\":\"f1\",\"name\":\"save.tar\"}]}"
                     : "{\"files\":[]}";
      return true;
    }
    if (method == "GET" &&
        url.find("googleapis.com/drive/v3/files?q=name") != std::string::npos) {
      out.status = 200;
      out.body = "{\"files\":[]}";
      return true;
    }
    if (method == "POST" &&
        url == "https://www.googleapis.com/drive/v3/files?fields=id") {
      ++folder_create_calls;
      out.status = 200;
      out.body = "{\"id\":\"folder_123\"}";
      return true;
    }
    if (method == "GET" &&
        url.find("googleapis.com/drive/v3/files/folder_123") !=
            std::string::npos) {
      out.status = 200;
      out.body = "{\"id\":\"folder_123\",\"trashed\":false}";
      return true;
    }
    if (method == "GET" &&
        url.find("in%20parents") != std::string::npos) {
      out.status = 200;
      out.body = "{\"files\":[{\"id\":\"f1\",\"name\":\"save.tar\"}]}";
      return true;
    }
    if (method == "POST" &&
        url.find("/upload/drive/v3/files") != std::string::npos) {
      ++upload_calls;
      const std::string marker = "Content-Type: application/x-tar\r\n\r\n";
      const size_t p = body.find(marker);
      const size_t e = body.rfind("\r\n--maxhen_gdrive_boundary_9080--");
      if (p != std::string::npos && e != std::string::npos && e > p + marker.size())
        uploaded_tar = body.substr(p + marker.size(), e - (p + marker.size()));
      out.status = 200;
      out.body = "{\"id\":\"f1\",\"name\":\"save.tar\"}";
      return true;
    }
    out.status = 404;
    out.body = "{}";
    return true;
  }

  bool download_to_file(const std::string &url, const std::string &bearer,
                        const std::string &dest_path,
                        HttpResponse &out) override {
    (void)url;
    (void)bearer;
    out = {};
    ++download_calls;
    if (!write_file_atomic(dest_path.c_str(), uploaded_tar.data(),
                           uploaded_tar.size())) {
      out.error = "write failed";
      return false;
    }
    out.status = 200;
    return true;
  }

  bool upload_resumable(const std::string &method, const std::string &init_url,
                        const std::string &bearer,
                        const std::string &metadata_json,
                        const std::string &file_content_type,
                        const std::string &file_path,
                        HttpResponse &out) override {
    (void)bearer;
    (void)file_content_type;
    last_upload_method = method;
    last_upload_url = init_url;
    last_upload_meta = metadata_json;
    out = {};
    ++upload_calls;
    FILE *f = std::fopen(file_path.c_str(), "rb");
    if (!f) {
      out.error = "cannot open tar";
      return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) {
      std::fclose(f);
      out.error = "empty tar";
      return false;
    }
    uploaded_tar.resize(static_cast<size_t>(sz));
    const size_t nr = std::fread(uploaded_tar.data(), 1, uploaded_tar.size(), f);
    std::fclose(f);
    if (nr != uploaded_tar.size()) {
      out.error = "short read";
      return false;
    }
    out.status = 200;
    out.body = "{\"id\":\"f1\",\"name\":\"save.tar\"}";
    return true;
  }
};

static int test_gdrive_oauth_backup_and_restore(void) {
  char tmpl[] = "/tmp/maxhen_gdrive_XXXXXX";
  char *dir = ::mkdtemp(tmpl);
  TEST_ASSERT_TRUE(dir != nullptr);
  const std::string root(dir);
  const std::string data_root = root + "/data";
  const std::string tmp_root = root + "/custom_tmp";

  FakeHttpClient fake;
  set_http_client(&fake);
  set_roots(data_root, tmp_root);

  std::string msg;
  TEST_ASSERT_TRUE(save_config("cid_1", "csec_1", msg));

  // Seed a refresh token with expired access_token so ensure_access_token
  // exercises the OAuth refresh path.
  const std::string tok_path = data_root + "/gdrive_token.json";
  const std::string tok_json =
      "{\"access_token\":\"old\",\"refresh_token\":\"rtok_1\",\"expires_at\":1}";
  TEST_ASSERT_TRUE(
      write_file_atomic(tok_path.c_str(), tok_json.data(), tok_json.size()));
  set_roots(data_root, tmp_root);

  // Create a sample save directory under a SaveDataStore home_root for delta-sync.
  const std::string home_root = root + "/home";
  const std::string vault_root = root + "/vault";
  const std::string save_dir = home_root + "/10000000/savedata_prospero/PPSA00001";
  TEST_ASSERT_EQ_INT(0, ::mkdir(home_root.c_str(), 0777));
  TEST_ASSERT_EQ_INT(0, ::mkdir((home_root + "/10000000").c_str(), 0777));
  TEST_ASSERT_EQ_INT(0, ::mkdir((home_root + "/10000000/savedata_prospero").c_str(), 0777));
  TEST_ASSERT_EQ_INT(0, ::mkdir(save_dir.c_str(), 0777));
  const std::string save_file = save_dir + "/slot0.bin";
  TEST_ASSERT_TRUE(write_file_atomic(save_file.c_str(), "SAVE_DATA_42", 12));

  max::daemon::SaveDataStore store(home_root, vault_root);

  // Delta-sync pass 1: refreshes token, creates folder, uploads 1 save (POST).
  TEST_ASSERT_EQ_INT(1, run_delta_sync_pass(store));
  TEST_ASSERT_EQ_INT(1, fake.token_refresh_calls);
  TEST_ASSERT_EQ_INT(1, fake.folder_create_calls);
  TEST_ASSERT_EQ_INT(1, fake.upload_calls);
  TEST_ASSERT_STREQ("POST", fake.last_upload_method.c_str());
  TEST_ASSERT_TRUE(fake.last_upload_meta.find("\"parents\"") != std::string::npos);
  TEST_ASSERT_TRUE(!fake.uploaded_tar.empty());

  // Delta-sync pass 2 (unchanged): skips upload!
  TEST_ASSERT_EQ_INT(0, run_delta_sync_pass(store));
  TEST_ASSERT_EQ_INT(1, fake.upload_calls);

  // Mutate save (different size so fingerprint changes deterministically) -> pass 3 overwrites existing file via PATCH.
  fake.simulate_existing_file = true;
  TEST_ASSERT_TRUE(write_file_atomic(save_file.c_str(), "SAVE_DATA_9999", 14));
  TEST_ASSERT_EQ_INT(1, run_delta_sync_pass(store));
  TEST_ASSERT_EQ_INT(2, fake.upload_calls);
  TEST_ASSERT_STREQ("PATCH", fake.last_upload_method.c_str());
  TEST_ASSERT_TRUE(fake.last_upload_url.find("/upload/drive/v3/files/f1?") != std::string::npos);
  TEST_ASSERT_TRUE(fake.last_upload_meta.find("\"parents\"") == std::string::npos);
  fake.simulate_existing_file = false;

  // List backups reuses cached folder + fresh token.
  std::string list_json;
  TEST_ASSERT_TRUE(list_backups_json(list_json, msg));
  TEST_ASSERT_TRUE(list_json.find("save.tar") != std::string::npos);

  // Restore -> goes through HttpClient::download_to_file (no libcurl leak!).
  const std::string dst_save = root + "/save_dst";
  TEST_ASSERT_TRUE(restore_backup("f1", dst_save, msg));
  TEST_ASSERT_EQ_INT(1, fake.download_calls);

  FILE *f = std::fopen((dst_save + "/slot0.bin").c_str(), "rb");
  TEST_ASSERT_TRUE(f != nullptr);
  char buf[32]{};
  const size_t nr = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  TEST_ASSERT_EQ_U64(14u, nr);
  TEST_ASSERT_STREQ("SAVE_DATA_9999", buf);

  // Verify >4 MB save archive (regression for old 4 MB read_file_str cap).
  const std::string big_dir = root + "/big_save";
  TEST_ASSERT_EQ_INT(0, ::mkdir(big_dir.c_str(), 0777));
  const std::string big_file = big_dir + "/huge.bin";
  std::string big_data(5u * 1024u * 1024u, 'Z');
  TEST_ASSERT_TRUE(
      write_file_atomic(big_file.c_str(), big_data.data(), big_data.size()));
  TEST_ASSERT_TRUE(backup_dir(big_dir, "PPSA38500_big.tar", msg));
  TEST_ASSERT_TRUE(fake.uploaded_tar.size() > 5u * 1024u * 1024u);

  set_http_client(nullptr);
  (void)rmtree(root.c_str());
  return 0;
}

static int test_gdrive_parse_resumable_location(void) {
  const std::string loc1 = parse_resumable_location(
      "Location: https://www.googleapis.com/upload/drive/v3/files?upload_id=abc\r\n");
  TEST_ASSERT_STREQ(
      "https://www.googleapis.com/upload/drive/v3/files?upload_id=abc",
      loc1.c_str());
  const std::string loc2 =
      parse_resumable_location("location:\t  https://example.test/session/1 \r\n");
  TEST_ASSERT_STREQ("https://example.test/session/1", loc2.c_str());
  const std::string loc3 =
      parse_resumable_location("Content-Type: application/json\r\n");
  TEST_ASSERT_STREQ("", loc3.c_str());
  const std::string loc4 = parse_resumable_location("Location:   \r\n");
  TEST_ASSERT_STREQ("", loc4.c_str());
  const std::string loc5 = parse_resumable_location("short");
  TEST_ASSERT_STREQ("", loc5.c_str());
  return 0;
}

} // namespace

extern "C" int test_gdrive_sync_suite(void) {
  int failures = 0;
  failures += max_test_run("gdrive_parse_resumable_location", test_gdrive_parse_resumable_location);
  failures += max_test_run("gdrive_oauth_backup_and_restore", test_gdrive_oauth_backup_and_restore);
  return failures;
}
