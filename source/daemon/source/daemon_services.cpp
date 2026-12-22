/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Manages optional payload servers (ftpsrv, binldr, shsrv, gdbsrv, rpcsrv)
 * and klogsrv on PS5 & PS4, modeled on nexHEN's service manager.
 */

#include "daemon_services.hpp"
#include "daemon_ftp.hpp"
#include "daemon_klog.hpp"
#include "daemon_pbs.hpp"
#include "globalconf.hpp"

#include "elfldr_remote.h"
#include <max/log.h>
#include <max/proc_query.h>
#include <max/settings.hpp>

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <mutex>
#include <netinet/in.h>
#include <signal.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace max::daemon::services {
namespace {

struct ServiceSpec {
  const char *name;
  const char *file;
  uint16_t port;
};

constexpr ServiceSpec kServices[] = {
    {"ftpsrv", "ftpsrv.elf", 2121},
    {"binsrv", "binldr.elf", 9090},
    {"shsrv", "shsrv.elf", 2323},
    {"gdbsrv", "gdbsrv.elf", 2159},
    {"rpcsrv", "rpcsrv.elf", 733},
};

std::mutex g_svc_mu;

bool port_open_local(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return false;
  timeval tv{};
  tv.tv_usec = 150000;
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  const bool ok =
      (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) ==
       0);
  ::close(fd);
  return ok;
}

bool find_service_elf(const char *file, std::string &out_path) {
  const char *dirs[] = {
      "/data/MaxHEN/services",
      "/data/MaxHEN/payloads",
      "/data/payloads",
  };
  for (const char *d : dirs) {
    std::string cand = std::string(d) + "/" + file;
    struct stat st {};
    if (::stat(cand.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_size > 64 && st.st_size <= 16 * 1024 * 1024) {
      out_path = std::move(cand);
      return true;
    }
  }
  return false;
}

bool read_file_bytes(const std::string &path, std::vector<uint8_t> &out) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size <= 0 ||
      st.st_size > 16 * 1024 * 1024) {
    ::close(fd);
    return false;
  }
  out.resize(static_cast<size_t>(st.st_size));
  size_t off = 0;
  while (off < out.size()) {
    const ssize_t n = ::read(fd, out.data() + off, out.size() - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (n == 0)
      break;
    off += static_cast<size_t>(n);
  }
  ::close(fd);
  return off == out.size();
}

void reconcile_one(const ServiceSpec &svc, bool want_enabled) {
  const pid_t pid = max_find_pid(svc.file);
  const bool running = (pid > 1) || port_open_local(svc.port);

  if (want_enabled && !running) {
    std::string path;
    if (!find_service_elf(svc.file, path)) {
      LOG_DEBUG("[services] %s enabled but %s not found in /data/MaxHEN/services",
                svc.name, svc.file);
      return;
    }
    std::vector<uint8_t> elf;
    if (!read_file_bytes(path, elf)) {
      LOG_WARN("[services] failed to read %s", path.c_str());
      return;
    }
    if (elfldr_remote_send_bytes_to(ELFLDR_REMOTE_PORT, elf.data(),
                                    elf.size())) {
      LOG_INFO("[services] started %s (%s) on :%u", svc.name, path.c_str(),
               svc.port);
    } else {
      LOG_WARN("[services] failed to launch %s via elfldr :%u", svc.name,
               ELFLDR_REMOTE_PORT);
    }
  } else if (!want_enabled && pid > 1) {
    LOG_INFO("[services] stopping %s (pid=%d)", svc.name, static_cast<int>(pid));
    (void)::kill(pid, SIGTERM);
    usleep(150000);
    if (max_find_pid(svc.file) == pid)
      (void)::kill(pid, SIGKILL);
  }
}

} // namespace

void sync() noexcept try {
  std::lock_guard<std::mutex> lk(g_svc_mu);
  const max::Settings cfg = g_settings.snapshot();
  max::daemon::klog::set_tcp_enabled(cfg.klog_server_enabled);

  if (cfg.svc_ftpsrv) {
    if (!max::daemon::ftp::is_running() && !port_open_local(2121)) {
      if (!max::daemon::ftp::start(2121, "/")) {
        reconcile_one(kServices[0], true);
      }
    }
  } else {
    max::daemon::ftp::stop();
    reconcile_one(kServices[0], false);
  }
  const bool wanted[5] = {
      false,
      cfg.svc_binsrv,
      cfg.svc_shsrv,
      cfg.svc_gdbsrv,
      cfg.svc_rpcsrv,
  };
  for (size_t i = 1; i < 5; ++i) {
    reconcile_one(kServices[i], wanted[i]);
  }
  if (cfg.svc_pbs)
    (void)max::daemon::pbs::start();
  else
    max::daemon::pbs::stop();
} catch (const std::bad_alloc &) {
  LOG_ERROR("[services] out of memory during service sync");
}

} // namespace max::daemon::services
