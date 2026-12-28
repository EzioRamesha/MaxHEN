#include "daemon_pkg_installer.hpp"
#include "dl_queue.hpp"
#include "url_resolver.hpp"
#include "fs_task_queue.hpp"
#include "game_profiles.hpp"
#include "http_router.hpp"
#include "pkg_stream.hpp"
#include "test_harness.h"

#include <max/fs.h>
#include <max/tree.h>

#include <cstdio>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

using namespace max::daemon::http;

static int test_fs_task_queue_copy_move_delete(void) {
  char tmpl[] = "/tmp/maxhen_fstask_XXXXXX";
  char *dir = ::mkdtemp(tmpl);
  TEST_ASSERT_TRUE(dir != nullptr);
  const std::string root(dir);

  const std::string src = root + "/a.txt";
  const std::string dst = root + "/b.txt";
  TEST_ASSERT_TRUE(write_file_atomic(src.c_str(), "HELLO_FS", 8));

  FsTaskQueue q;
  int st = 0;
  std::string err;
  TEST_ASSERT_TRUE(
      q.start(FsTaskOp::Copy, true, {FsTaskItem{src, dst, {}, false, 0, {}}},
              false, st, err));
  for (int i = 0; i < 200 && q.snapshot().active; ++i)
    ::usleep(5000);
  const FsTaskSnapshot snap = q.snapshot();
  TEST_ASSERT_TRUE(!snap.active);
  TEST_ASSERT_TRUE(snap.ok);
  TEST_ASSERT_TRUE(snap.op == FsTaskOp::Copy);
  TEST_ASSERT_EQ_U64(8u, snap.done_bytes);
  TEST_ASSERT_TRUE(FsTaskQueue::path_exists(dst));

  TEST_ASSERT_TRUE(
      q.start(FsTaskOp::Delete, true, {FsTaskItem{dst, "", {}, false, 0, {}}},
              false, st, err));
  for (int i = 0; i < 200 && q.snapshot().active; ++i)
    ::usleep(5000);
  TEST_ASSERT_TRUE(!q.snapshot().active);
  TEST_ASSERT_TRUE(q.snapshot().ok);
  TEST_ASSERT_TRUE(!FsTaskQueue::path_exists(dst));

  (void)rmtree(root.c_str());
  return 0;
}

static int test_pkg_stream_guard_range_and_transfer(void) {
  char tmpl[] = "/tmp/maxhen_pkgstream_XXXXXX";
  char *dir = ::mkdtemp(tmpl);
  TEST_ASSERT_TRUE(dir != nullptr);
  const std::string root(dir);
  TEST_ASSERT_EQ_INT(0, ::mkdir((root + "/PPSA01234").c_str(), 0777));

  max::daemon::PkgInstaller installer(nullptr, nullptr, {root});
  PkgStreamManager mgr(installer);
  std::string tid;
  TEST_ASSERT_TRUE(mgr.is_base_game_installed("PPSA01234_base.pkg", tid));
  TEST_ASSERT_STREQ("PPSA01234", tid.c_str());
  TEST_ASSERT_TRUE(
      !mgr.is_base_game_installed("PPSA01234_PATCH_01.02.pkg", tid));
  TEST_ASSERT_TRUE(!mgr.is_base_game_installed("PPSA01234_DLC.pkg", tid));

  const auto r1 = PkgStreamManager::parse_byte_range(
      "GET /x HTTP/1.1\r\nRange: bytes=10-29\r\n\r\n", 100);
  TEST_ASSERT_TRUE(r1.valid && r1.has_range);
  TEST_ASSERT_EQ_U64(10u, r1.start);
  TEST_ASSERT_EQ_U64(29u, r1.end);

  const auto r2 = PkgStreamManager::parse_byte_range(
      "GET /x HTTP/1.1\r\nRange: bytes=200-300\r\n\r\n", 100);
  TEST_ASSERT_TRUE(!r2.valid);

  auto sess = mgr.create_session("game.pkg", 16);
  std::string received;
  bool chunk_ok = false;
  std::thread consumer(
      [&]() { chunk_ok = mgr.request_chunk(sess, 0, 5, 5, received); });

  std::shared_ptr<PkgStreamReq> req;
  TEST_ASSERT_TRUE(mgr.poll_next(sess->id, 1000, req) ==
                   PkgStreamManager::PollResult::Ready);
  TEST_ASSERT_TRUE(req != nullptr);
  TEST_ASSERT_EQ_U64(0u, req->offset);
  TEST_ASSERT_EQ_U64(5u, req->length);
  TEST_ASSERT_TRUE(mgr.supply_data(sess->id, req->id, "PKG12"));

  consumer.join();
  TEST_ASSERT_TRUE(chunk_ok);
  TEST_ASSERT_STREQ("PKG12", received.c_str());

  (void)rmtree(dir);
  return 0;
}

static int test_dl_queue_lifecycle(void) {
  char tmpl[] = "/tmp/maxhen_dlq_XXXXXX";
  char *dir = ::mkdtemp(tmpl);
  TEST_ASSERT_TRUE(dir != nullptr);
  const std::string stage(dir);

  int downloads = 0;
  int installs = 0;
  DlQueueHooks hooks;
  hooks.stage_dir = stage;
  hooks.download = [&](const std::string &, const std::string &dest,
                       std::string &) {
    ++downloads;
    return write_file_atomic(dest.c_str(), "PKG", 3);
  };
  hooks.install_pkg = [&](const std::string &) {
    ++installs;
    return true;
  };

  DlQueue q(hooks);
  const std::string pkg = stage + "/game.pkg";
  const uint64_t id =
      q.enqueue("http://127.0.0.1/game.pkg", "game.pkg", pkg, true, true);
  TEST_ASSERT_TRUE(id > 0);
  for (int i = 0; i < 200; ++i) {
    const auto items = q.list();
    if (!items.empty() && items[0].status == DlStatus::Done)
      break;
    ::usleep(5000);
  }
  const auto items = q.list();
  TEST_ASSERT_EQ_U64(1u, items.size());
  TEST_ASSERT_TRUE(items[0].status == DlStatus::Done);
  TEST_ASSERT_STREQ("done", dl_status_name(items[0].status));
  TEST_ASSERT_EQ_INT(1, downloads);
  TEST_ASSERT_EQ_INT(1, installs);
  TEST_ASSERT_TRUE(!FsTaskQueue::path_exists(pkg));

  q.clear_finished();
  TEST_ASSERT_EQ_U64(0u, q.list().size());

  (void)rmtree(stage.c_str());
  return 0;
}

static int test_http_router_exact_prefix_and_headers(void) {
  HttpRouter r;
  int exact_hits = 0;
  int prefix_hits = 0;
  std::string seen_hdr;

  TEST_ASSERT_TRUE(r.register_route(
      "GET", "/api/fs/task", [&](const HttpRequest &) { ++exact_hits; }));
  TEST_ASSERT_TRUE(!r.register_route(
      "GET", "/api/fs/task", [&](const HttpRequest &) { ++exact_hits; }));
  TEST_ASSERT_TRUE(r.register_prefix(
      "GET", "/api/pkg/stream/", [&](const HttpRequest &rq) {
        ++prefix_hits;
        seen_hdr = rq.headers;
      }));

  HttpRequest req1{};
  req1.method = "GET";
  req1.path = "/api/fs/task";
  TEST_ASSERT_TRUE(r.dispatch(req1));
  TEST_ASSERT_EQ_INT(1, exact_hits);

  HttpRequest req2{};
  req2.method = "GET";
  req2.path = "/api/pkg/stream/s1/game.pkg";
  req2.headers = "Range: bytes=0-10";
  TEST_ASSERT_TRUE(r.dispatch(req2));
  TEST_ASSERT_EQ_INT(1, prefix_hits);
  TEST_ASSERT_STREQ("Range: bytes=0-10", seen_hdr.c_str());

  HttpRequest req3{};
  req3.method = "POST";
  req3.path = "/api/unknown";
  TEST_ASSERT_TRUE(!r.dispatch(req3));
  return 0;
}

int test_fs_task_queue_custom_and_hooks(void) {
  bool custom_ran = false;
  bool unzip_ran = false;
  FsTaskHooks hooks;
  hooks.unzip = [&](const FsTaskItem &it, int &out_files, std::string &,
                    bool) -> bool {
    unzip_ran = (it.password == "pw" && it.delete_after);
    out_files = 3;
    return unzip_ran;
  };
  FsTaskQueue q(hooks);
  FsTaskItem custom_it;
  custom_it.custom_fn = [&](std::string &) -> bool {
    custom_ran = true;
    return true;
  };
  int status = 0;
  std::string err;
  TEST_ASSERT_TRUE(q.start(FsTaskOp::Custom, true, {custom_it}, false, status, err));
  for (int i = 0; i < 50 && q.snapshot().active; ++i)
    usleep(10000);
  TEST_ASSERT_TRUE(!q.snapshot().active);
  TEST_ASSERT_TRUE(q.snapshot().ok);
  TEST_ASSERT_TRUE(custom_ran);

  FsTaskItem uz_it;
  uz_it.from = "/tmp/a.rar";
  uz_it.to = "/tmp/out";
  uz_it.password = "pw";
  uz_it.delete_after = true;
  TEST_ASSERT_TRUE(q.start(FsTaskOp::Unzip, true, {uz_it}, false, status, err));
  for (int i = 0; i < 50 && q.snapshot().active; ++i)
    usleep(10000);
  TEST_ASSERT_TRUE(!q.snapshot().active);
  TEST_ASSERT_TRUE(q.snapshot().ok);
  TEST_ASSERT_TRUE(unzip_ran);
  TEST_ASSERT_TRUE(q.snapshot().completion_id >= 2);

  max::daemon::game_profiles::GameProfile gp;
  TEST_ASSERT_EQ_INT(70, gp.fan_threshold);
  TEST_ASSERT_TRUE(!gp.enabled);
  return 0;
}

static int test_url_resolver(void) {
  std::string out;
  TEST_ASSERT_TRUE(rewrite_hoster_url("https://pixeldrain.com/u/abc123", out));
  TEST_ASSERT_STREQ("https://pixeldrain.com/api/file/abc123?download", out.c_str());

  TEST_ASSERT_TRUE(rewrite_hoster_url(
      "https://drive.google.com/file/d/1AbCdEfG/view?usp=sharing", out));
  TEST_ASSERT_STREQ(
      "https://drive.usercontent.google.com/download?id=1AbCdEfG&export=download&confirm=t",
      out.c_str());

  TEST_ASSERT_TRUE(rewrite_hoster_url(
      "https://www.dropbox.com/s/xyz/game.pkg?dl=0&foo=bar", out));
  TEST_ASSERT_STREQ("https://www.dropbox.com/s/xyz/game.pkg?foo=bar&dl=1",
                    out.c_str());

  TEST_ASSERT_TRUE(rewrite_hoster_url(
      "https://github.com/user/repo/blob/main/file.pkg", out));
  TEST_ASSERT_STREQ("https://github.com/user/repo/raw/main/file.pkg",
                    out.c_str());

  TEST_ASSERT_TRUE(!rewrite_hoster_url("https://example.com/direct.pkg", out));
  return 0;
}

static int test_dl_queue_state_persistence_and_speed_limit(void) {
  const std::string state_file = "/tmp/maxhen_test_dlqueue_state.json";
  (void)::unlink(state_file.c_str());

  {
    max::daemon::http::DlQueueHooks h;
    h.state_path = state_file;
    h.download_ex = [](const std::string &, const std::string &,
                       const std::function<bool()> &should_stop,
                       const std::function<void(uint64_t, uint64_t)> &,
                       std::string &err) -> bool {
      while (!should_stop()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      err = "Stopped";
      return false;
    };
    max::daemon::http::DlQueue q(h);
    q.set_speed_limit_kbps(10240);
    TEST_ASSERT_EQ_U64(10240, q.speed_limit_kbps());
    const uint64_t id = q.enqueue("https://example.com/a.pkg", "a.pkg",
                                  "/tmp/a.pkg", false, false, 8);
    TEST_ASSERT_TRUE(id > 0);
    q.pause(id);
    const uint64_t id2 = q.enqueue("https://example.com/b.pkg", "b.pkg",
                                   "/tmp/b.pkg", true, false, 16);
    TEST_ASSERT_TRUE(id2 > id);
  }

  {
    max::daemon::http::DlQueueHooks h;
    h.state_path = state_file;
    h.download_ex = [](const std::string &, const std::string &,
                       const std::function<bool()> &,
                       const std::function<void(uint64_t, uint64_t)> &,
                       std::string &) -> bool { return true; };
    h.install_pkg_ex = [](const std::string &, bool) { return true; };
    max::daemon::http::DlQueue q2(h);
    TEST_ASSERT_EQ_U64(10240, q2.speed_limit_kbps());
    const auto items = q2.list();
    TEST_ASSERT_EQ_U64(2, items.size());
    TEST_ASSERT_TRUE(items[0].status == max::daemon::http::DlStatus::Paused);
    TEST_ASSERT_STREQ("a.pkg", items[0].name.c_str());
    TEST_ASSERT_STREQ("b.pkg", items[1].name.c_str());
    TEST_ASSERT_EQ_U64(16, items[1].connections);
  }

  (void)::unlink(state_file.c_str());
  return 0;
}

} // namespace

extern "C" int test_web_studio_queues_suite(void) {
  int failures = 0;
  failures += max_test_run("fs_task_queue_copy_move_delete",
                           test_fs_task_queue_copy_move_delete);
  failures += max_test_run("fs_task_queue_custom_and_hooks",
                           test_fs_task_queue_custom_and_hooks);
  failures += max_test_run("pkg_stream_guard_range_and_transfer",
                           test_pkg_stream_guard_range_and_transfer);
  failures += max_test_run("dl_queue_lifecycle", test_dl_queue_lifecycle);
  failures += max_test_run("dl_queue_state_persistence_and_speed_limit",
                           test_dl_queue_state_persistence_and_speed_limit);
  failures += max_test_run("http_router_exact_prefix_and_headers",
                           test_http_router_exact_prefix_and_headers);
  failures += max_test_run("url_resolver", test_url_resolver);
  return failures;
}
