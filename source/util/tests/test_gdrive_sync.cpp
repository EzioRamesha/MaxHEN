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
  int token_refresh_calls = 0;
  int folder_create_calls = 0;
  int upload_calls = 0;
  int download_calls = 0;

  bool request(const std::string &method, const std::string &url,
               const std::string &bearer, const std::string &content_type,
               const std::string &body, long &out_code, std::string &out_resp,
               std::string &out_err) override {
    (void)bearer;
    (void)content_type;
    (void)out_err;
    if (url == "https://oauth2.googleapis.com/token") {
      ++token_refresh_calls;
      out_code = 200;
      out_resp = "{\"access_token\":\"tok_fresh\",\"expires_in\":3600}";
      return true;
    }
    if (method == "GET" &&
        url.find("googleapis.com/drive/v3/files?q=name") != std::string::npos) {
      out_code = 200;
      out_resp = "{\"files\":[]}";
      return true;
    }
    if (method == "POST" &&
        url == "https://www.googleapis.com/drive/v3/files?fields=id") {
      ++folder_create_calls;
      out_code = 200;
      out_resp = "{\"id\":\"folder_123\"}";
      return true;
    }
    if (method == "GET" &&
        url.find("googleapis.com/drive/v3/files/folder_123") !=
            std::string::npos) {
      out_code = 200;
      out_resp = "{\"id\":\"folder_123\",\"trashed\":false}";
      return true;
    }
    if (method == "GET" &&
        url.find("in%20parents") != std::string::npos) {
      out_code = 200;
      out_resp = "{\"files\":[{\"id\":\"f1\",\"name\":\"save.tar\"}]}";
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
      out_code = 200;
      out_resp = "{\"id\":\"f1\",\"name\":\"save.tar\"}";
      return true;
    }
    out_code = 404;
    out_resp = "{}";
    return true;
  }

  bool download_to_file(const std::string &url, const std::string &bearer,
                        const std::string &dest_path, long &out_code,
                        std::string &out_err) override {
    (void)url;
    (void)bearer;
    ++download_calls;
    if (!write_file_atomic(dest_path.c_str(), uploaded_tar.data(),
                           uploaded_tar.size())) {
      out_err = "write failed";
      return false;
    }
    out_code = 200;
    return true;
  }
};

static int test_gdrive_oauth_backup_and_restore(void) {
  char tmpl[] = "/tmp/maxhen_gdrive_XXXXXX";
  char *dir = ::mkdtemp(tmpl);
  TEST_ASSERT_TRUE(dir != nullptr);
  const std::string root(dir);

  FakeHttpClient fake;
  set_http_client(&fake);
  set_data_root(root);

  std::string msg;
  TEST_ASSERT_TRUE(save_config("cid_1", "csec_1", msg));

  // Seed a refresh token with expired access_token so ensure_access_token
  // exercises the OAuth refresh path.
  const std::string tok_path = root + "/gdrive_token.json";
  const std::string tok_json =
      "{\"access_token\":\"old\",\"refresh_token\":\"rtok_1\",\"expires_at\":1}";
  TEST_ASSERT_TRUE(
      write_file_atomic(tok_path.c_str(), tok_json.data(), tok_json.size()));
  set_data_root(root);

  // Create a sample save directory.
  const std::string src_save = root + "/save_src";
  TEST_ASSERT_EQ_INT(0, ::mkdir(src_save.c_str(), 0777));
  const std::string save_file = src_save + "/slot0.bin";
  TEST_ASSERT_TRUE(write_file_atomic(save_file.c_str(), "SAVE_DATA_42", 12));

  // Backup -> refreshes token, creates folder, uploads TAR.
  TEST_ASSERT_TRUE(backup_dir(src_save, "PPSA00001.tar", msg));
  TEST_ASSERT_EQ_INT(1, fake.token_refresh_calls);
  TEST_ASSERT_EQ_INT(1, fake.folder_create_calls);
  TEST_ASSERT_EQ_INT(1, fake.upload_calls);
  TEST_ASSERT_TRUE(!fake.uploaded_tar.empty());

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
  TEST_ASSERT_EQ_U64(12u, nr);
  TEST_ASSERT_STREQ("SAVE_DATA_42", buf);

  set_http_client(nullptr);
  (void)rmtree(root.c_str());
  return 0;
}

} // namespace

extern "C" int test_gdrive_sync_suite(void) {
  int failures = 0;
  failures += max_test_run("gdrive_oauth_backup_and_restore", test_gdrive_oauth_backup_and_restore);
  return failures;
}
