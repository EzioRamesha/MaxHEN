/* Copyright (C) 2026 MaxHEN
 *
 * Built-in zero-copy FTP server (zftpd, MIT) controller.
 */
#include "daemon_ftp.hpp"

#include <max/log.h>

#include <atomic>
#include <mutex>

#if !defined(MAX_HOST_TEST)
extern "C" {
#include "ftp/ftp_server.h"
}
#endif

namespace max::daemon::ftp {
namespace {

std::mutex g_mu;
std::atomic<bool> g_running{false};
#if !defined(MAX_HOST_TEST)
ftp_server_context_t g_ctx{};
bool g_ctx_inited = false;
#endif

} // namespace

bool start(uint16_t port, const char *root) noexcept {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_running.load(std::memory_order_acquire))
    return true;
#if defined(MAX_HOST_TEST)
  (void)port;
  (void)root;
  g_running.store(true, std::memory_order_release);
  return true;
#else
  const char *r = (root && root[0]) ? root : "/";
  if (ftp_server_init(&g_ctx, "0.0.0.0", port, r) != FTP_OK) {
    LOG_WARN("[zftpd] ftp_server_init failed on :%u", static_cast<unsigned>(port));
    return false;
  }
  g_ctx_inited = true;
  if (ftp_server_start(&g_ctx) != FTP_OK) {
    LOG_WARN("[zftpd] ftp_server_start failed on :%u", static_cast<unsigned>(port));
    ftp_server_cleanup(&g_ctx);
    g_ctx_inited = false;
    return false;
  }
  g_running.store(true, std::memory_order_release);
  LOG_INFO("[zftpd] Built-in zero-copy FTP listening on :%u (root=%s)",
           static_cast<unsigned>(port), r);
  return true;
#endif
}

void stop() noexcept {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_running.load(std::memory_order_acquire))
    return;
  g_running.store(false, std::memory_order_release);
#if !defined(MAX_HOST_TEST)
  if (g_ctx_inited) {
    ftp_server_stop(&g_ctx);
    ftp_server_cleanup(&g_ctx);
    g_ctx_inited = false;
    LOG_INFO("[zftpd] Built-in FTP stopped");
  }
#endif
}

bool is_running() noexcept {
  return g_running.load(std::memory_order_acquire);
}

} // namespace max::daemon::ftp
