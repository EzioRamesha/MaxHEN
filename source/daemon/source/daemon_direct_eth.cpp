/* Copyright (C) 2026 MaxHEN / ps5-direct-transfer contributors
 *
 * Brings up eth0 with 10.55.0.2/30 for direct PC-to-PS5 transfers while
 * keeping Wi-Fi and the default route untouched.
 */
#include "daemon_direct_eth.hpp"

#include "daemon_housekeeping.hpp"
#include "globalconf.hpp"
#include <max/log.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(__ORBIS__)
#include <sys/sockio.h>
struct in_aliasreq {
  char ifra_name[IFNAMSIZ];
  struct sockaddr_in ifra_addr;
  struct sockaddr_in ifra_broadaddr;
  struct sockaddr_in ifra_mask;
};
#elif defined(__PROSPERO__) || defined(__FreeBSD__)
#include <netinet/in_var.h>
#include <sys/sockio.h>
#endif

namespace max::daemon::direct_eth {
namespace {

constexpr int kPollIntervalMs = 2000;
std::atomic<bool> g_attached{false};
std::atomic<bool> g_last_up{false};

void fill_inet(struct sockaddr_in *sin, const char *addr) noexcept {
  std::memset(sin, 0, sizeof(*sin));
#if defined(__ORBIS__) || defined(__PROSPERO__) || defined(__FreeBSD__) || \
    defined(__APPLE__)
  sin->sin_len = sizeof(*sin);
#endif
  sin->sin_family = AF_INET;
  (void)::inet_pton(AF_INET, addr, &sin->sin_addr);
}

void on_direct_eth_timer(uintptr_t, void *) noexcept {
  const max::Settings cfg = g_settings.snapshot();
  if (!cfg.direct_eth_enabled) {
    g_last_up.store(false, std::memory_order_release);
    return;
  }
  if (!link_ok()) {
    if (ensure_link_up()) {
      if (!g_last_up.exchange(true, std::memory_order_acq_rel)) {
        LOG_INFO("[direct-eth] %s up at %s/30 (Wi-Fi/default route untouched)",
                 kInterface, kAddress);
      }
    } else {
      if (g_last_up.exchange(false, std::memory_order_acq_rel)) {
        LOG_WARN("[direct-eth] failed restoring %s: %s", kInterface,
                 std::strerror(errno));
      }
    }
  } else {
    g_last_up.store(true, std::memory_order_release);
  }
}

void schedule_or_cancel(max::lifecycle::KqueueReactor &reactor) noexcept {
  const max::Settings cfg = g_settings.snapshot();
  if (cfg.direct_eth_enabled) {
    on_direct_eth_timer(0, nullptr);
    (void)reactor.set_periodic_timer(
        max::daemon::housekeeping::kTimerDirectEth, kPollIntervalMs,
        on_direct_eth_timer, nullptr);
  } else {
    reactor.cancel_timer(max::daemon::housekeeping::kTimerDirectEth);
    g_last_up.store(false, std::memory_order_release);
  }
}

} // namespace

bool link_ok() noexcept {
  struct sockaddr_in want {};
  fill_inet(&want, kAddress);

  struct ifaddrs *list = nullptr;
  if (::getifaddrs(&list) != 0 || !list)
    return false;

  bool ok = false;
  for (struct ifaddrs *ifa = list; ifa && !ok; ifa = ifa->ifa_next) {
    const auto *sin =
        reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_addr);
    ok = sin && sin->sin_family == AF_INET && ifa->ifa_name &&
         std::strcmp(ifa->ifa_name, kInterface) == 0 &&
         sin->sin_addr.s_addr == want.sin_addr.s_addr &&
         (ifa->ifa_flags & IFF_UP) != 0;
  }
  ::freeifaddrs(list);
  return ok;
}

bool ensure_link_up() noexcept {
#if defined(__ORBIS__) || defined(__PROSPERO__) || defined(__FreeBSD__)
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0)
    return false;

  struct ifreq ifr {};
  ::strlcpy(ifr.ifr_name, kInterface, sizeof(ifr.ifr_name));
  int err = ::ioctl(fd, SIOCGIFFLAGS, &ifr);
  if (err == 0) {
    /* Keep existing Sony interface flags and just ensure IFF_UP. */
    ifr.ifr_flags |= IFF_UP;
    err = ::ioctl(fd, SIOCSIFFLAGS, &ifr);
  }
  if (err == 0) {
    struct in_aliasreq req {};
    ::strlcpy(req.ifra_name, kInterface, sizeof(req.ifra_name));
    fill_inet(&req.ifra_addr, kAddress);
    fill_inet(&req.ifra_broadaddr, kBroadcast);
    fill_inet(&req.ifra_mask, kNetmask);
    err = ::ioctl(fd, SIOCAIFADDR, &req);
  }
  const int saved = errno;
  ::close(fd);
  errno = saved;
  return err == 0;
#else
  return link_ok();
#endif
}

std::string status_json() {
  const max::Settings cfg = g_settings.snapshot();
  const bool up = link_ok();
  std::string out = "{\"ok\":true,\"enabled\":";
  out += cfg.direct_eth_enabled ? "true" : "false";
  out += ",\"up\":";
  out += up ? "true" : "false";
  out += ",\"iface\":\"";
  out += kInterface;
  out += "\",\"ip\":\"";
  out += kAddress;
  out += "\"}";
  return out;
}

} // namespace max::daemon::direct_eth

void direct_eth_attach(max::lifecycle::KqueueReactor &reactor) noexcept {
  max::daemon::direct_eth::g_attached.store(true, std::memory_order_release);
  max::daemon::direct_eth::schedule_or_cancel(reactor);
}

void direct_eth_detach(max::lifecycle::KqueueReactor &reactor) noexcept {
  max::daemon::direct_eth::g_attached.store(false, std::memory_order_release);
  reactor.cancel_timer(max::daemon::housekeeping::kTimerDirectEth);
}

void direct_eth_notify_config_changed() noexcept {
  if (!max::daemon::direct_eth::g_attached.load(std::memory_order_acquire))
    return;
  max::daemon::direct_eth::schedule_or_cancel(
      max::daemon::housekeeping::reactor());
}
