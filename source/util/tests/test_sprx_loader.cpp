/* Host unit tests for the SPRX loader policy layer (no PS5 SDK). */
#include "test_harness.h"
#include "test_support.h"

#include <max/sprx_loader.hpp>

#include <cstdio>
#include <limits.h>
#include <string>
#include <vector>
#include <unistd.h>

namespace {

struct FakeRuntime final : max::sprx::IRemoteSprxRuntime {
  std::vector<max::sprx::LoadStatus> responses;
  std::string received_path;
  int find_calls = 0;
  int load_calls = 0;
  size_t response_index = 0;
  bool loaded = false;
  bool cleanup_ok = true;
  int64_t error_remote_result = -1;

  bool find_loaded(pid_t, std::string_view,
                   max::sprx::ModuleInfo *out) const noexcept override {
    auto *self = const_cast<FakeRuntime *>(this);
    ++self->find_calls;
    if (!loaded)
      return false;
    if (out)
      out->handle = 42;
    return true;
  }

  max::sprx::LoadResult load(pid_t pid, std::string_view path,
                               std::string_view,
                               const max::sprx::LoadOptions &) noexcept override {
    ++load_calls;
    received_path.assign(path.data(), path.size());
    const auto status = response_index < responses.size()
                            ? responses[response_index++]
                            : max::sprx::LoadStatus::Loaded;
    max::sprx::LoadResult result;
    result.status = status;
    result.pid = pid;
    result.module_handle = status == max::sprx::LoadStatus::Loaded ? 42 : 0;
    result.remote_result =
        status == max::sprx::LoadStatus::Loaded ? 0 : error_remote_result;
    result.cleanup_ok = cleanup_ok;
    if (status == max::sprx::LoadStatus::Loaded)
      loaded = true;
    return result;
  }
};

struct FakeAccess final : max::sprx::ITargetAccessPolicy {
  max::sprx::AccessStatus prepare_status = max::sprx::AccessStatus::Allowed;
  max::sprx::AccessStatus restore_status = max::sprx::AccessStatus::Allowed;
  std::string rewritten_path;
  int prepares = 0;
  int restores = 0;

  max::sprx::AccessResult prepare(pid_t, std::string_view) noexcept override {
    ++prepares;
    return {prepare_status, rewritten_path};
  }

  max::sprx::AccessResult restore(pid_t, std::string_view) noexcept override {
    ++restores;
    return {restore_status, {}};
  }
};

bool make_request_file(std::string *path) {
  char raw[256] = {};
  if (max_test_write_temp_text_file(".sprx", "test", raw, sizeof(raw)) != 0)
    return false;
  *path = raw;
  return true;
}

max::sprx::LoadRequest request_for(pid_t pid, const std::string &path) {
  max::sprx::LoadRequest request;
  request.pid = pid;
  request.title_id = "CUSA12345";
  request.path = path;
  request.options.retry_delay_ms = 0;
  return request;
}

int test_allowlist_and_canonicalize() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  const std::string link = path + ".link";
  unlink(link.c_str());
  TEST_ASSERT_EQ_INT(0, symlink(path.c_str(), link.c_str()));

  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_exact("CUSA12345"));
  FakeRuntime runtime;
  FakeAccess access;
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  auto result = loader.load(request_for(123, link));

  TEST_ASSERT_TRUE(result.succeeded());
  TEST_ASSERT_EQ_INT(1, result.attempts);
  char resolved[PATH_MAX] = {};
  TEST_ASSERT_TRUE(realpath(path.c_str(), resolved) != nullptr);
  TEST_ASSERT_STREQ(resolved, runtime.received_path.c_str());
  TEST_ASSERT_EQ_INT(1, access.prepares);
  TEST_ASSERT_EQ_INT(1, access.restores);
  unlink(link.c_str());
  unlink(path.c_str());
  return 0;
}

int test_title_allowlist_denies_before_runtime() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_exact("CUSA99999"));
  FakeRuntime runtime;
  FakeAccess access;
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  const auto result = loader.load(request_for(123, path));
  TEST_ASSERT_EQ_INT(static_cast<int>(max::sprx::LoadStatus::PolicyDenied),
                     static_cast<int>(result.status));
  TEST_ASSERT_EQ_INT(0, runtime.load_calls);
  TEST_ASSERT_EQ_INT(0, access.prepares);
  unlink(path.c_str());
  return 0;
}

int test_retry_and_failure_state() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_prefix("CUSA"));
  FakeRuntime runtime;
  runtime.responses = {max::sprx::LoadStatus::Timeout,
                       max::sprx::LoadStatus::AttachFailed,
                       max::sprx::LoadStatus::Loaded};
  FakeAccess access;
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  auto request = request_for(123, path);
  request.options.max_attempts = 3;
  const auto result = loader.load(request);
  TEST_ASSERT_TRUE(result.succeeded());
  TEST_ASSERT_EQ_INT(3, result.attempts);
  TEST_ASSERT_EQ_INT(3, runtime.load_calls);
  TEST_ASSERT_EQ_INT(3, access.prepares);
  TEST_ASSERT_EQ_INT(3, access.restores);
  unlink(path.c_str());
  return 0;
}

int test_retry_exhausted_preserves_cause() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_exact("CUSA12345"));
  FakeRuntime runtime;
  runtime.responses = {max::sprx::LoadStatus::Timeout,
                       max::sprx::LoadStatus::Timeout};
  FakeAccess access;
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  auto request = request_for(123, path);
  request.options.max_attempts = 2;
  const auto result = loader.load(request);
  TEST_ASSERT_EQ_INT(static_cast<int>(max::sprx::LoadStatus::RetryExhausted),
                     static_cast<int>(result.status));
  TEST_ASSERT_EQ_INT(static_cast<int>(max::sprx::LoadStatus::Timeout),
                     static_cast<int>(result.underlying_status));
  TEST_ASSERT_EQ_INT(2, result.attempts);
  unlink(path.c_str());
  return 0;
}

int test_unresolved_cleanup_stops_retry() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_exact("CUSA12345"));
  FakeRuntime runtime;
  runtime.responses = {max::sprx::LoadStatus::Timeout,
                       max::sprx::LoadStatus::Loaded};
  runtime.cleanup_ok = false;
  FakeAccess access;
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  auto request = request_for(123, path);
  request.options.max_attempts = 2;
  const auto result = loader.load(request);
  TEST_ASSERT_EQ_INT(static_cast<int>(max::sprx::LoadStatus::Timeout),
                     static_cast<int>(result.status));
  TEST_ASSERT_EQ_INT(1, result.attempts);
  TEST_ASSERT_EQ_INT(1, runtime.load_calls);
  TEST_ASSERT_TRUE(!result.cleanup_ok);
  unlink(path.c_str());
  return 0;
}

int test_access_prepare_failure() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_exact("CUSA12345"));
  FakeRuntime runtime;
  FakeAccess access;
  access.prepare_status = max::sprx::AccessStatus::Denied;
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  const auto result = loader.load(request_for(123, path));
  TEST_ASSERT_EQ_INT(static_cast<int>(max::sprx::LoadStatus::PolicyDenied),
                     static_cast<int>(result.status));
  TEST_ASSERT_EQ_INT(0, runtime.load_calls);
  TEST_ASSERT_EQ_INT(1, access.prepares);
  TEST_ASSERT_EQ_INT(0, access.restores);
  unlink(path.c_str());
  return 0;
}

int test_remote_error_fails_fast_and_formats_code() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_exact("CUSA12345"));
  FakeRuntime runtime;
  runtime.responses = {max::sprx::LoadStatus::RemoteError,
                       max::sprx::LoadStatus::Loaded};
  runtime.error_remote_result = static_cast<int32_t>(0x80020063u);
  FakeAccess access;
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  auto request = request_for(123, path);
  request.options.max_attempts = 3;
  const auto result = loader.load(request);
  TEST_ASSERT_EQ_INT(static_cast<int>(max::sprx::LoadStatus::RemoteError),
                     static_cast<int>(result.status));
  TEST_ASSERT_EQ_INT(1, result.attempts);
  TEST_ASSERT_EQ_INT(1, runtime.load_calls);
  TEST_ASSERT_EQ_INT(1, access.prepares);
  TEST_ASSERT_EQ_INT(1, access.restores);
  const std::string formatted = max::sprx::format_load_error(result);
  TEST_ASSERT_STREQ("remote-error (0x80020063)", formatted.c_str());

  max::sprx::LoadResult retry_ex{};
  retry_ex.status = max::sprx::LoadStatus::RetryExhausted;
  retry_ex.underlying_status = max::sprx::LoadStatus::Timeout;
  const std::string retry_formatted = max::sprx::format_load_error(retry_ex);
  TEST_ASSERT_STREQ("retry-exhausted (timeout)", retry_formatted.c_str());
  unlink(path.c_str());
  return 0;
}

int test_access_policy_rewrites_target_path() {
  std::string path;
  TEST_ASSERT_TRUE(make_request_file(&path));
  max::sprx::TitleIdAllowlist allowlist;
  TEST_ASSERT_TRUE(allowlist.add_exact("CUSA12345"));
  FakeRuntime runtime;
  FakeAccess access;
  access.rewritten_path = "/download0/.max_sprx/staged.sprx";
  max::sprx::SprxLoader loader(runtime, access, allowlist);
  const auto result = loader.load(request_for(123, path));
  TEST_ASSERT_TRUE(result.succeeded());
  TEST_ASSERT_STREQ("/download0/.max_sprx/staged.sprx",
                    runtime.received_path.c_str());
  unlink(path.c_str());
  return 0;
}

} // namespace

extern "C" int test_sprx_loader_suite(void) {
  int failures = 0;
  failures += max_test_run("sprx_allowlist_canonicalize",
                             test_allowlist_and_canonicalize);
  failures += max_test_run("sprx_title_allowlist_denies",
                             test_title_allowlist_denies_before_runtime);
  failures += max_test_run("sprx_retry_state", test_retry_and_failure_state);
  failures += max_test_run("sprx_retry_exhausted", test_retry_exhausted_preserves_cause);
  failures += max_test_run("sprx_unresolved_cleanup", test_unresolved_cleanup_stops_retry);
  failures += max_test_run("sprx_access_prepare_failure",
                             test_access_prepare_failure);
  failures += max_test_run("sprx_remote_error_fast_fail",
                             test_remote_error_fails_fast_and_formats_code);
  failures += max_test_run("sprx_access_rewrites_target_path",
                             test_access_policy_rewrites_target_path);
  return failures;
}
