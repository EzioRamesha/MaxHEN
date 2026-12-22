/* Copyright (C) 2026 MaxHEN
 *
 * Built-in PBS-Payload live H.264 + PCM broadcast service adapter.
 */
#include "daemon_pbs.hpp"

#include "max_thread.hpp"
#include <max/log.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <unistd.h>

#if !defined(MAX_HOST_TEST)
extern "C" {
int pbs_embedded_main(int argc, char **argv);
int pbs_h264_server_port(void);
int pbs_h264_server_running(void);
void pbs_h264_server_stop(void);
}
#endif

namespace max::daemon::pbs {
namespace {

std::mutex g_mu;
std::atomic<bool> g_running{false};
bool g_thread_joinable = false;
pthread_t g_thread{};
std::string g_profile = "1080p";
std::string g_last_error;

std::string normalize_profile(const std::string &in) {
  if (in == "720p" || in == "1080p" || in == "1440p" || in == "2160p")
    return in;
  return "1080p";
}

void *pbs_worker(void *arg) {
  auto *prof = static_cast<std::string *>(arg);
  const std::string chosen = prof ? *prof : "1080p";
  delete prof;

#if !defined(MAX_HOST_TEST)
  char arg0[] = "max_pbs";
  char arg1[] = "avserve";
  char arg2_buf[16]{};
  std::snprintf(arg2_buf, sizeof(arg2_buf), "%s", chosen.c_str());
  char *argv[] = {arg0, arg1, arg2_buf, nullptr};
  LOG_INFO("[pbs] Starting built-in broadcast stream (%s)", chosen.c_str());
  const int rc = pbs_embedded_main(3, argv);
  if (rc != 0) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_running.load(std::memory_order_acquire)) {
      g_last_error = "Broadcast exited (fw unsupported or Avcap2 busy, rc=" +
                     std::to_string(rc) + ")";
      LOG_WARN("[pbs] %s", g_last_error.c_str());
    }
  }
#endif
  g_running.store(false, std::memory_order_release);
  return nullptr;
}

} // namespace

bool start(const std::string &profile, std::string *err_out) noexcept {
#if defined(MAX_HOST_TEST)
  std::lock_guard<std::mutex> lk(g_mu);
  g_profile = normalize_profile(profile);
  g_last_error.clear();
  g_running.store(true, std::memory_order_release);
  (void)err_out;
  return true;
#else
  pthread_t old_th{};
  bool join_old = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_running.load(std::memory_order_acquire))
      return true;
    if (g_thread_joinable) {
      old_th = g_thread;
      g_thread_joinable = false;
      join_old = true;
    }
  }
  if (join_old)
    (void)pthread_join(old_th, nullptr);

  std::lock_guard<std::mutex> lk(g_mu);
  if (g_running.load(std::memory_order_acquire))
    return true;
  g_profile = normalize_profile(profile);
  g_last_error.clear();
  auto *arg = new std::string(g_profile);
  g_running.store(true, std::memory_order_release);
  if (max::daemon::pthread_create_with_stack(&g_thread, pbs_worker, arg) != 0) {
    delete arg;
    g_running.store(false, std::memory_order_release);
    g_last_error = "Failed to start broadcast worker thread";
    if (err_out)
      *err_out = g_last_error;
    return false;
  }
  g_thread_joinable = true;
  return true;
#endif
}

void stop() noexcept {
#if defined(MAX_HOST_TEST)
  std::lock_guard<std::mutex> lk(g_mu);
  g_running.store(false, std::memory_order_release);
  return;
#else
  pthread_t th{};
  bool should_join = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_running.store(false, std::memory_order_release);
    pbs_h264_server_stop();
    if (g_thread_joinable) {
      th = g_thread;
      g_thread_joinable = false;
      should_join = true;
    }
  }
  if (should_join)
    (void)pthread_join(th, nullptr);
#endif
}

bool set_profile(const std::string &profile, std::string *err_out) noexcept {
  const std::string norm = normalize_profile(profile);
  const bool was_running = g_running.load(std::memory_order_acquire);
  if (was_running)
    stop();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_profile = norm;
  }
  if (was_running)
    return start(norm, err_out);
  return true;
}

PbsStatus status() noexcept {
  std::lock_guard<std::mutex> lk(g_mu);
  PbsStatus st{};
  st.running = g_running.load(std::memory_order_acquire);
#if !defined(MAX_HOST_TEST)
  st.active = (pbs_h264_server_running() != 0);
  st.port = pbs_h264_server_port();
#else
  st.active = st.running;
  st.port = st.running ? 7520 : 0;
#endif
  st.profile = g_profile;
  st.last_error = g_last_error;
  return st;
}

} // namespace max::daemon::pbs
