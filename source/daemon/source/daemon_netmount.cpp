#include "daemon_netmount.hpp"

#include "http_codec.hpp"
#include <max/log.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#if !defined(MAX_HOST_TEST)
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/uio.h>
#endif

namespace max::daemon::netmount {
namespace {

constexpr const char *kSharesFile = "/data/MaxHEN/netmount_shares.txt";
constexpr const char *kCacheRoot = "/data/MaxHEN/netcache";
#if !defined(MAX_HOST_TEST)
constexpr size_t kMaxMountPathLen = 87; // FreeBSD MNAMELEN - 1
#endif

std::mutex g_mu;
std::vector<NetShare> g_shares;
std::vector<ActiveMount> g_mounts;
bool g_initialized = false;

std::string trim(std::string s) {
  while (!s.empty() &&
         (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
          s.front() == '\n')) {
    s.erase(s.begin());
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
          s.back() == '\n')) {
    s.pop_back();
  }
  return s;
}

void ensure_dir(const std::string &path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); i++) {
    cur.push_back(path[i]);
    if (path[i] == '/' || i + 1 == path.size()) {
      if (cur.size() > 1) {
        ::mkdir(cur.c_str(), 0777);
      }
    }
  }
}

void save_shares_locked() {
  ensure_dir("/data/MaxHEN");
  std::ofstream ofs(kSharesFile, std::ios::trunc);
  if (!ofs.is_open()) {
    return;
  }
  for (const auto &s : g_shares) {
    ofs << s.name << "|" << s.kind << "|" << s.url << "\n";
  }
}

void load_shares_locked() {
  g_shares.clear();
  std::ifstream ifs(kSharesFile);
  if (!ifs.is_open()) {
    return;
  }
  std::string line;
  while (std::getline(ifs, line)) {
    line = trim(line);
    if (line.empty()) {
      continue;
    }
    size_t p1 = line.find('|');
    size_t p2 = (p1 == std::string::npos) ? std::string::npos
                                          : line.find('|', p1 + 1);
    if (p1 == std::string::npos || p2 == std::string::npos) {
      continue;
    }
    NetShare s;
    s.name = line.substr(0, p1);
    s.kind = line.substr(p1 + 1, p2 - p1 - 1);
    s.url = line.substr(p2 + 1);
    if (!s.name.empty() && !s.url.empty()) {
      g_shares.push_back(std::move(s));
    }
  }
}

#if !defined(MAX_HOST_TEST)
bool http_get_simple(const std::string &url, std::string &body_out,
                     std::string &err_out) {
  if (url.rfind("http://", 0) != 0) {
    err_out = "Only http:// LAN shares support directory browsing";
    return false;
  }
  std::string rest = url.substr(7);
  size_t slash = rest.find('/');
  std::string hostport = (slash == std::string::npos) ? rest : rest.substr(0, slash);
  std::string path = (slash == std::string::npos) ? "/" : rest.substr(slash);
  std::string host = hostport;
  std::string port = "80";
  size_t colon = hostport.rfind(':');
  if (colon != std::string::npos) {
    host = hostport.substr(0, colon);
    port = hostport.substr(colon + 1);
  }

  struct addrinfo hints {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
    err_out = "DNS/host lookup failed for " + host;
    return false;
  }

  int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    ::freeaddrinfo(res);
    err_out = "socket() failed";
    return false;
  }

  struct timeval tv {};
  tv.tv_sec = 4;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  if (::connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
    ::close(fd);
    ::freeaddrinfo(res);
    err_out = "Failed to connect to " + hostport;
    return false;
  }
  ::freeaddrinfo(res);

  std::string req = "GET " + path + " HTTP/1.1\r\nHost: " + hostport +
                    "\r\nConnection: close\r\nUser-Agent: MaxHEN-NetMount/1.0\r\n\r\n";
  size_t sent = 0;
  while (sent < req.size()) {
    ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
    if (n <= 0) {
      ::close(fd);
      err_out = "HTTP send failed";
      return false;
    }
    sent += static_cast<size_t>(n);
  }

  std::string raw;
  char buf[4096];
  while (raw.size() < 2 * 1024 * 1024) {
    ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      break;
    }
    raw.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);

  size_t hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string::npos) {
    err_out = "Malformed HTTP response";
    return false;
  }
  body_out = raw.substr(hdr_end + 4);
  return true;
}

bool do_nullfs_mount(const std::string &src, const std::string &dst,
                     std::string &err_out) {
  if (src.size() > kMaxMountPathLen || dst.size() > kMaxMountPathLen) {
    err_out = "Mount path exceeds FreeBSD MNAMELEN (87 chars)";
    return false;
  }
  ensure_dir(src);
  ensure_dir(dst);
  struct iovec iov[6];
  char fstype_k[] = "fstype";
  char fstype_v[] = "nullfs";
  char from_k[] = "from";
  char fspath_k[] = "fspath";
  iov[0].iov_base = fstype_k;
  iov[0].iov_len = sizeof(fstype_k);
  iov[1].iov_base = fstype_v;
  iov[1].iov_len = sizeof(fstype_v);
  iov[2].iov_base = from_k;
  iov[2].iov_len = sizeof(from_k);
  iov[3].iov_base = const_cast<char *>(src.c_str());
  iov[3].iov_len = src.size() + 1;
  iov[4].iov_base = fspath_k;
  iov[4].iov_len = sizeof(fspath_k);
  iov[5].iov_base = const_cast<char *>(dst.c_str());
  iov[5].iov_len = dst.size() + 1;

  if (::nmount(iov, 6, 0) != 0) {
    err_out = std::string("nmount(nullfs) failed: ") + std::strerror(errno);
    return false;
  }
  return true;
}

bool do_unmount_safe(const std::string &dst, std::string &err_out) {
  for (int attempt = 0; attempt < 10; attempt++) {
    if (::unmount(dst.c_str(), 0) == 0) {
      return true;
    }
    if (errno == EINVAL || errno == ENOENT) {
      return true;
    }
    if (errno != EBUSY) {
      err_out = std::string("unmount failed: ") + std::strerror(errno);
      return false;
    }
    ::usleep(100000);
  }
  err_out = "Mount point busy (EBUSY) - close game before unmounting";
  return false;
}
#endif

} // namespace

void init() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_initialized) {
    return;
  }
  load_shares_locked();
  g_initialized = true;
}

void shutdown_unmount_all() {
  std::lock_guard<std::mutex> lk(g_mu);
#if !defined(MAX_HOST_TEST)
  for (auto &m : g_mounts) {
    if (m.active && !m.mount_point.empty()) {
      std::string ignored;
      do_unmount_safe(m.mount_point, ignored);
      m.active = false;
    }
  }
#endif
  g_mounts.clear();
}

std::vector<NetShare> list_shares() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_initialized) {
    load_shares_locked();
    g_initialized = true;
  }
  return g_shares;
}

bool add_share(const std::string &name, const std::string &url,
               std::string &err_out) {
  std::string n = trim(name);
  std::string u = trim(url);
  if (n.empty() || n.find('|') != std::string::npos) {
    err_out = "Invalid share name";
    return false;
  }
  std::string kind;
  if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) {
    kind = "http";
  } else if (u.rfind("smb://", 0) == 0 || u.rfind("/", 0) == 0) {
    kind = (u.rfind("/", 0) == 0) ? "local" : "smb";
  } else {
    err_out = "URL must start with http://, smb://, or /";
    return false;
  }

  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_initialized) {
    load_shares_locked();
    g_initialized = true;
  }
  for (auto &s : g_shares) {
    if (s.name == n) {
      s.url = u;
      s.kind = kind;
      save_shares_locked();
      return true;
    }
  }
  g_shares.push_back({n, u, kind});
  save_shares_locked();
  return true;
}

bool remove_share(const std::string &name) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_initialized) {
    load_shares_locked();
    g_initialized = true;
  }
  const size_t before = g_shares.size();
  g_shares.erase(std::remove_if(g_shares.begin(), g_shares.end(),
                                [&](const NetShare &s) { return s.name == name; }),
                 g_shares.end());
  if (g_shares.size() != before) {
    save_shares_locked();
    return true;
  }
  return false;
}

bool browse_share(const std::string &share_name,
                  std::vector<RemoteGameEntry> &out, std::string &err_out) {
  out.clear();
  NetShare target;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_initialized) {
      load_shares_locked();
      g_initialized = true;
    }
    bool found = false;
    for (const auto &s : g_shares) {
      if (s.name == share_name) {
        target = s;
        found = true;
        break;
      }
    }
    if (!found) {
      err_out = "Share not found: " + share_name;
      return false;
    }
  }

  if (target.kind == "local") {
    DIR *d = ::opendir(target.url.c_str());
    if (!d) {
      err_out = "Cannot open directory: " + target.url;
      return false;
    }
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
      std::string nm(ent->d_name);
      if (nm == "." || nm == "..") {
        continue;
      }
      if (http::is_valid_tid(nm)) {
        RemoteGameEntry e;
        e.tid = nm;
        e.name = nm;
        e.url = target.url + "/" + nm;
        out.push_back(std::move(e));
      }
    }
    ::closedir(d);
    return true;
  }

#if defined(MAX_HOST_TEST)
  err_out = "Remote HTTP browse unavailable in host test";
  return false;
#else
  std::string html;
  if (!http_get_simple(target.url, html, err_out)) {
    return false;
  }
  size_t pos = 0;
  while (pos < html.size()) {
    size_t h = html.find("href=\"", pos);
    if (h == std::string::npos) {
      break;
    }
    size_t start = h + 6;
    size_t end = html.find('"', start);
    if (end == std::string::npos) {
      break;
    }
    pos = end + 1;
    std::string link = html.substr(start, end - start);
    while (!link.empty() && link.back() == '/') {
      link.pop_back();
    }
    size_t slash = link.rfind('/');
    std::string leaf = (slash == std::string::npos) ? link : link.substr(slash + 1);
    if (http::is_valid_tid(leaf)) {
      RemoteGameEntry e;
      e.tid = leaf;
      e.name = leaf;
      e.url = target.url;
      if (!e.url.empty() && e.url.back() != '/') {
        e.url.push_back('/');
      }
      e.url += leaf;
      out.push_back(std::move(e));
    }
  }
  return true;
#endif
}

bool mount_game(const std::string &share_name, const std::string &tid,
                const std::string &local_override, std::string &err_out) {
  if (!http::is_valid_tid(tid)) {
    err_out = "Invalid Title ID";
    return false;
  }

  std::string src_dir = local_override;
  std::string src_url;
  if (src_dir.empty()) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto &s : g_shares) {
      if (s.name == share_name) {
        src_url = s.url;
        if (s.kind == "local") {
          src_dir = s.url + "/" + tid;
        }
        break;
      }
    }
  }
  if (src_dir.empty()) {
    src_dir = std::string(kCacheRoot) + "/" + tid;
  }

  const std::string mount_pt = "/system_ex/app/" + tid;

#if defined(MAX_HOST_TEST)
  (void)err_out;
  std::lock_guard<std::mutex> lk(g_mu);
  g_mounts.push_back({tid, src_url, src_dir, mount_pt,
                      static_cast<uint64_t>(std::time(nullptr)), true});
  return true;
#else
  if (!do_nullfs_mount(src_dir, mount_pt, err_out)) {
    return false;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  for (auto &m : g_mounts) {
    if (m.tid == tid) {
      m.source_url = src_url;
      m.local_path = src_dir;
      m.mount_point = mount_pt;
      m.mounted_at = static_cast<uint64_t>(std::time(nullptr));
      m.active = true;
      return true;
    }
  }
  g_mounts.push_back({tid, src_url, src_dir, mount_pt,
                      static_cast<uint64_t>(std::time(nullptr)), true});
  LOG_INFO("[netmount] Mounted %s -> %s", src_dir.c_str(), mount_pt.c_str());
  return true;
#endif
}

bool unmount_game(const std::string &tid, std::string &err_out) {
  if (!http::is_valid_tid(tid)) {
    err_out = "Invalid Title ID";
    return false;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  for (auto it = g_mounts.begin(); it != g_mounts.end(); ++it) {
    if (it->tid == tid) {
#if !defined(MAX_HOST_TEST)
      if (!do_unmount_safe(it->mount_point, err_out)) {
        return false;
      }
#endif
      g_mounts.erase(it);
      return true;
    }
  }
  err_out = "No active mount for " + tid;
  return false;
}

std::vector<ActiveMount> list_mounts() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_mounts;
}

} // namespace max::daemon::netmount
