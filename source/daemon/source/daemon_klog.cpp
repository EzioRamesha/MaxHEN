#include "daemon_klog.hpp"

#include "globalconf.hpp"
#include "klog_ring_analyzer.hpp"

#include <max/log.h>
#include <max/settings.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace max::daemon::klog {
namespace {

constexpr size_t kRingCap = 128 * 1024;
constexpr uint16_t kKlogTcpPort = 3232;
constexpr size_t kMaxTcpClients = 8;

struct TcpClient {
  int fd = -1;
  uint64_t sent_seq = 0;
};

std::mutex g_mu;
KlogRingAnalyzer g_analyzer(kRingCap);
std::time_t g_last_crash_ts = 0;

std::atomic<bool> g_running{false};
std::atomic<bool> g_tcp_enabled{false};
std::atomic<bool> g_klog_open{false};
std::atomic<bool> g_unmount_deadlock{false};
void (*g_emergency_cb)(const char *reason, bool severe_freeze) = nullptr;
pthread_t g_thread{};
bool g_thread_started = false;

std::string write_crash_file(const std::string &reason,
                             const std::vector<char> &snap) {
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir("/data/MaxHEN/crashes", 0777);
  const std::time_t now = std::time(nullptr);
  char path[128]{};
  std::snprintf(path, sizeof(path), "/data/MaxHEN/crashes/crash_%lld.log",
                static_cast<long long>(now));
  const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (fd < 0)
    return {};
  const std::string hdr = "# MaxHEN Crash Blackbox (" + reason + ")\n";
  (void)::write(fd, hdr.data(), hdr.size());
  size_t off = 0;
  while (off < snap.size()) {
    const ssize_t nw = ::write(fd, snap.data() + off, snap.size() - off);
    if (nw <= 0)
      break;
    off += static_cast<size_t>(nw);
  }
  ::close(fd);
  return path;
}

int open_tcp_listener() {
  const int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0)
    return -1;
  const int one = 1;
  (void)::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  const int flags = ::fcntl(s, F_GETFL, 0);
  if (flags >= 0)
    (void)::fcntl(s, F_SETFL, flags | O_NONBLOCK);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(kKlogTcpPort);
  if (::bind(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0 ||
      ::listen(s, 8) != 0) {
    ::close(s);
    return -1;
  }
  return s;
}

void close_clients(std::vector<TcpClient> &clients) {
  for (auto &c : clients) {
    if (c.fd >= 0) {
      ::close(c.fd);
      c.fd = -1;
    }
  }
  clients.clear();
}

void *klog_worker(void *) {
  int kfd = -1;
  int proxy_fd = -1;
  int listen_fd = -1;
  std::vector<TcpClient> clients;
  char buf[4096];

  while (g_running.load(std::memory_order_acquire)) {
    if (kfd < 0 && proxy_fd < 0) {
      kfd = ::open("/dev/klog", O_RDONLY | O_NONBLOCK, 0);
      if (kfd >= 0) {
        g_klog_open.store(true, std::memory_order_release);
        LOG_INFO("[klog] opened /dev/klog directly");
      } else if (listen_fd < 0) {
        // If /dev/klog is busy (external klogsrv holds it), mirror 127.0.0.1:3232.
        const int s = ::socket(AF_INET, SOCK_STREAM, 0);
        if (s >= 0) {
          timeval tv{};
          tv.tv_usec = 200000;
          (void)::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
          sockaddr_in addr{};
          addr.sin_family = AF_INET;
          addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
          addr.sin_port = htons(kKlogTcpPort);
          if (::connect(s, reinterpret_cast<const sockaddr *>(&addr),
                        sizeof(addr)) == 0) {
            const int flags = ::fcntl(s, F_GETFL, 0);
            if (flags >= 0)
              (void)::fcntl(s, F_SETFL, flags | O_NONBLOCK);
            proxy_fd = s;
            g_klog_open.store(true, std::memory_order_release);
            LOG_INFO("[klog] mirroring external klogsrv on 127.0.0.1:%u",
                     kKlogTcpPort);
          } else {
            ::close(s);
            g_klog_open.store(false, std::memory_order_release);
          }
        }
      }
    }

    const int src_fd = (kfd >= 0) ? kfd : proxy_fd;
    if (src_fd >= 0) {
      for (int iter = 0; iter < 16; ++iter) {
        const ssize_t n = (kfd >= 0) ? ::read(kfd, buf, sizeof(buf))
                                     : ::recv(proxy_fd, buf, sizeof(buf), 0);
        if (n > 0) {
          KlogAction act{};
          void (*cb)(const char *, bool) = nullptr;
          std::vector<char> snap_copy;
          {
            std::lock_guard<std::mutex> lock(g_mu);
            const std::time_t now = std::time(nullptr);
            act = g_analyzer.ingest(
                std::string_view(buf, static_cast<size_t>(n)), now);
            if (g_analyzer.unmount_deadlock())
              g_unmount_deadlock.store(true, std::memory_order_release);
            if (act.write_snapshot) {
              g_last_crash_ts = now;
              snap_copy = g_analyzer.recent_snapshot();
            }
            if (act.trigger_emergency_backup && g_emergency_cb)
              cb = g_emergency_cb;
          }
          if (act.write_snapshot)
            (void)write_crash_file(act.crash_reason, snap_copy);
          if (cb)
            cb(act.crash_reason.c_str(), act.severe_freeze);
          continue;
        }
        if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
          if (kfd >= 0) {
            ::close(kfd);
            kfd = -1;
          } else if (proxy_fd >= 0) {
            ::close(proxy_fd);
            proxy_fd = -1;
          }
          g_klog_open.store(false, std::memory_order_release);
        }
        break;
      }
    }

    const bool want_tcp =
        g_tcp_enabled.load(std::memory_order_acquire) && (proxy_fd < 0);
    if (want_tcp && listen_fd < 0) {
      listen_fd = open_tcp_listener();
      if (listen_fd >= 0)
        LOG_INFO("[klog] TCP server listening on :%u", kKlogTcpPort);
    } else if (!want_tcp && listen_fd >= 0) {
      ::close(listen_fd);
      listen_fd = -1;
      close_clients(clients);
    }

    if (listen_fd >= 0) {
      for (;;) {
        const int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0)
          break;
        if (clients.size() >= kMaxTcpClients) {
          ::close(cfd);
          continue;
        }
        const int flags = ::fcntl(cfd, F_GETFL, 0);
        if (flags >= 0)
          (void)::fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
        const int one = 1;
        (void)::setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        uint64_t cur_seq = 0;
        {
          std::lock_guard<std::mutex> lock(g_mu);
          const uint64_t tot = g_analyzer.total_seq();
          cur_seq = tot > 8192 ? tot - 8192 : 0;
        }
        clients.push_back({cfd, cur_seq});
      }

      for (size_t i = 0; i < clients.size();) {
        uint64_t next_seq = clients[i].sent_seq;
        const std::string chunk = tail(clients[i].sent_seq, 16384, next_seq);
        bool drop = false;
        if (!chunk.empty()) {
          const ssize_t s = ::send(clients[i].fd, chunk.data(), chunk.size(),
                                   MSG_NOSIGNAL);
          if (s > 0) {
            clients[i].sent_seq += static_cast<uint64_t>(s);
          } else if (s < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                     errno != EINTR) {
            drop = true;
          }
        } else {
          clients[i].sent_seq = next_seq;
        }
        if (drop) {
          ::close(clients[i].fd);
          clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
        } else {
          ++i;
        }
      }
    }

    if (src_fd >= 0) {
      struct pollfd pfd {};
      pfd.fd = src_fd;
      pfd.events = POLLIN;
      (void)::poll(&pfd, 1, 100);
    } else {
      ::usleep(want_tcp ? 200 * 1000 : 1000 * 1000);
    }
  }

  if (kfd >= 0)
    ::close(kfd);
  if (proxy_fd >= 0)
    ::close(proxy_fd);
  if (listen_fd >= 0)
    ::close(listen_fd);
  close_clients(clients);
  g_klog_open.store(false, std::memory_order_release);
  return nullptr;
}

} // namespace

bool start() noexcept {
  if (g_running.exchange(true, std::memory_order_acq_rel))
    return true;
  g_tcp_enabled.store(g_settings.snapshot().klog_server_enabled,
                      std::memory_order_release);
  if (pthread_create(&g_thread, nullptr, klog_worker, nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    return false;
  }
  g_thread_started = true;
  return true;
}

void stop() noexcept {
  if (!g_running.exchange(false, std::memory_order_acq_rel))
    return;
  if (g_thread_started) {
    (void)pthread_join(g_thread, nullptr);
    g_thread_started = false;
  }
}

void set_tcp_enabled(bool enabled) noexcept {
  g_tcp_enabled.store(enabled, std::memory_order_release);
}

bool is_tcp_enabled() noexcept {
  return g_tcp_enabled.load(std::memory_order_acquire);
}

bool is_klog_open() noexcept {
  return g_klog_open.load(std::memory_order_acquire);
}

std::string tail(uint64_t since_seq, size_t max_bytes, uint64_t &out_seq) {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_analyzer.tail(since_seq, max_bytes, out_seq);
}

std::string capture_crash_snapshot(const std::string &reason) {
  std::vector<char> snap;
  {
    std::lock_guard<std::mutex> lock(g_mu);
    snap = g_analyzer.recent_snapshot();
  }
  return write_crash_file(reason.empty() ? "manual snapshot" : reason, snap);
}

bool unmount_deadlock_active() noexcept {
  return g_unmount_deadlock.load(std::memory_order_acquire);
}

std::string unmount_deadlock_tid() {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_analyzer.unmount_tid();
}

std::string last_crash_reason() {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_analyzer.last_crash_reason();
}

std::time_t last_crash_ts() noexcept {
  std::lock_guard<std::mutex> lock(g_mu);
  return g_last_crash_ts;
}

void set_emergency_backup_callback(
    void (*cb)(const char *reason, bool severe_freeze)) noexcept {
  std::lock_guard<std::mutex> lock(g_mu);
  g_emergency_cb = cb;
}

} // namespace max::daemon::klog
