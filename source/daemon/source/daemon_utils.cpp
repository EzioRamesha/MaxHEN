/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Shared daemon helpers (file/net/app query) — pure kernel PID/AppInfo lookup
 * (avoids blocking SceSystemService IPC that can hang during game launch/exit).
 */

#include "daemon_ops.hpp"

#include <max/proc.h>
#include <max/rtld_inspector.hpp>
#include <max/ucred.h>

#include <arpa/inet.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

typedef struct daemon_app_info {
  uint32_t app_id;
  uint64_t unknown1;
  uint32_t app_type;
  char title_id[10];
  char unknown2[0x3c];
} daemon_app_info_t;

extern "C" int sceKernelGetAppInfo(pid_t pid, daemon_app_info_t *info);
extern "C" int sceSystemServiceGetAppIdOfRunningBigApp();
extern "C" int _sceApplicationGetAppId(int pid, int *appid);

namespace {

bool is_game_tid(const char *tid) {
  if (!tid || std::strlen(tid) < 9)
    return false;
  return std::strncmp(tid, "PPSA", 4) == 0 ||
         std::strncmp(tid, "CUSA", 4) == 0;
}

} // namespace

bool get_running_app_tid(std::string &title_id, int &big_app_id) {
  static std::mutex s_mtx;
  static std::chrono::steady_clock::time_point s_last{};
  static bool s_cached_ok = false;
  static int s_cached_appid = -1;
  static std::string s_cached_tid;

  std::lock_guard<std::mutex> lk(s_mtx);
  const auto now = std::chrono::steady_clock::now();
  if (s_last.time_since_epoch().count() != 0 &&
      (now - s_last) < std::chrono::milliseconds(500)) {
    big_app_id = s_cached_appid;
    title_id = s_cached_tid;
    return s_cached_ok;
  }

  std::vector<pid_t> pids;
  bool found = false;
  int found_appid = -1;
  std::string found_tid;

  if (max::rtld::enumerate_pids(pids)) {
    for (const pid_t pid : pids) {
      if (pid <= 1)
        continue;
      daemon_app_info_t info{};
      if (sceKernelGetAppInfo(pid, &info) != 0)
        continue;
      char tid_buf[sizeof(info.title_id) + 1] = {};
      std::memcpy(tid_buf, info.title_id, sizeof(info.title_id));
      if (info.app_id > 0 && is_game_tid(tid_buf)) {
        found = true;
        found_appid = static_cast<int>(info.app_id);
        found_tid = tid_buf;
        break;
      }
    }
  }

  if (!found) {
    const int appid = sceSystemServiceGetAppIdOfRunningBigApp();
    if (appid > 0) {
      for (int j = 2; j <= 9999; ++j) {
        int bappid = 0;
        if (_sceApplicationGetAppId(j, &bappid) < 0 || bappid != appid)
          continue;
        daemon_app_info_t info{};
        if (sceKernelGetAppInfo(static_cast<pid_t>(j), &info) == 0 &&
            info.app_id > 0) {
          char tid_buf[sizeof(info.title_id) + 1] = {};
          std::memcpy(tid_buf, info.title_id, sizeof(info.title_id));
          if (is_game_tid(tid_buf)) {
            found = true;
            found_appid = static_cast<int>(info.app_id);
            found_tid = tid_buf;
          }
        }
        break;
      }
    }
  }

  s_last = now;
  s_cached_ok = found;
  s_cached_appid = found_appid;
  s_cached_tid = found_tid;
  big_app_id = found_appid;
  title_id = found_tid;
  return found;
}

int get_running_bigapp_id_fast() {
  std::string tid;
  int app_id = -1;
  return get_running_app_tid(tid, app_id) ? app_id : -1;
}

bool sync_system_clock_ntp(int64_t *out_unix, std::string *out_utc,
                           std::string *out_err) {
  static constexpr const char *kNtpServers[] = {
      "216.239.35.0",   // time.google.com
      "216.239.35.4",   // time2.google.com
      "162.159.200.1",  // time.cloudflare.com
      "129.6.15.28",    // time.nist.gov
  };
  int64_t unix_sec = 0;
  for (const char *srv : kNtpServers) {
    const int s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
      continue;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(123);
    uint8_t pkt[48]{};
    pkt[0] = 0x1b;
    bool ok = (::inet_pton(AF_INET, srv, &addr.sin_addr) == 1) &&
              (::sendto(s, pkt, sizeof(pkt), 0,
                        reinterpret_cast<const sockaddr *>(&addr),
                        sizeof(addr)) == static_cast<ssize_t>(sizeof(pkt)));
    struct pollfd pfd{s, POLLIN, 0};
    ok = ok && (::poll(&pfd, 1, 2000) == 1) &&
         (::recv(s, pkt, sizeof(pkt), 0) == static_cast<ssize_t>(sizeof(pkt)));
    ::close(s);
    if (ok && (pkt[0] & 7) == 4 && pkt[1] != 0) {
      const uint32_t stamp = (static_cast<uint32_t>(pkt[40]) << 24) |
                             (static_cast<uint32_t>(pkt[41]) << 16) |
                             (static_cast<uint32_t>(pkt[42]) << 8) |
                             static_cast<uint32_t>(pkt[43]);
      const int64_t sec = static_cast<int64_t>(stamp) - 2208988800LL;
      if (sec > 1700000000LL) {
        unix_sec = sec;
        break;
      }
    }
  }
  if (unix_sec <= 0) {
    if (out_err)
      *out_err = "NTP time server unreachable";
    return false;
  }
  struct timeval tv {};
  tv.tv_sec = static_cast<time_t>(unix_sec);
  tv.tv_usec = 0;
  const bool tv_ok = (::settimeofday(&tv, nullptr) == 0);
  bool rtc_ok = tv_ok;
#if defined(PS5) || defined(PPR)
  // PS5 Settings / SceShellUI read Sony RTC clock domains (16 = user wall
  // clock, 17 = network/NP clock, 19 = force domain 0), which require
  // SHELLCORE_AUTHID elevation to write.
  struct timespec ts {};
  ts.tv_sec = static_cast<time_t>(unix_sec);
  ts.tv_nsec = 0;
  const bool auth_ok = max_auth_acquire(SHELLCORE_AUTHID);
  int rc16 = ::clock_settime(static_cast<clockid_t>(16), &ts);
  if (rc16 != 0)
    rc16 = ::clock_settime(static_cast<clockid_t>(19), &ts);
  const int rc17 = ::clock_settime(static_cast<clockid_t>(17), &ts);
  if (auth_ok)
    max_auth_release();
  rtc_ok = (rc16 == 0 || rc17 == 0 || tv_ok);
#endif
  if (!rtc_ok) {
    if (out_err)
      *out_err = "settimeofday failed";
    return false;
  }
  if (out_unix)
    *out_unix = unix_sec;
  if (out_utc) {
    char utc[64]{};
    const time_t t = static_cast<time_t>(unix_sec);
    struct tm tm_utc {};
    (void)::gmtime_r(&t, &tm_utc);
    std::snprintf(utc, sizeof(utc), "%04d-%02d-%02d %02d:%02d:%02d UTC",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    *out_utc = utc;
  }
  return true;
}
