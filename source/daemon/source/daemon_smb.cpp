#include "daemon_smb.hpp"

#include "max_thread.hpp"
#include <max/log.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <unistd.h>

#if !defined(MAX_HOST_TEST)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mount.h>
#else
#include <sys/statvfs.h>
#endif

namespace max::daemon::smb {
namespace {

uint16_t rd16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t rd64(const uint8_t *p) {
  return static_cast<uint64_t>(rd32(p)) |
         (static_cast<uint64_t>(rd32(p + 4)) << 32);
}

#if !defined(MAX_HOST_TEST)
constexpr uint16_t SMB2_NEGOTIATE = 0x0000;
constexpr uint16_t SMB2_SESSION_SETUP = 0x0001;
constexpr uint16_t SMB2_LOGOFF = 0x0002;
constexpr uint16_t SMB2_TREE_CONNECT = 0x0003;
constexpr uint16_t SMB2_TREE_DISCONNECT = 0x0004;
constexpr uint16_t SMB2_CREATE = 0x0005;
constexpr uint16_t SMB2_CLOSE = 0x0006;
constexpr uint16_t SMB2_FLUSH = 0x0007;
constexpr uint16_t SMB2_READ = 0x0008;
constexpr uint16_t SMB2_WRITE = 0x0009;
constexpr uint16_t SMB2_ECHO = 0x000D;
constexpr uint16_t SMB2_QUERY_DIRECTORY = 0x000E;
constexpr uint16_t SMB2_QUERY_INFO = 0x0010;
constexpr uint16_t SMB2_SET_INFO = 0x0011;

constexpr uint32_t STATUS_SUCCESS = 0x00000000;
constexpr uint32_t STATUS_NO_MORE_FILES = 0x80000006;
constexpr uint32_t STATUS_NOT_IMPLEMENTED = 0xC0000002;
constexpr uint32_t STATUS_INVALID_PARAMETER = 0xC000000D;
constexpr uint32_t STATUS_END_OF_FILE = 0xC0000011;
constexpr uint32_t STATUS_ACCESS_DENIED = 0xC0000022;
constexpr uint32_t STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034;
constexpr uint32_t STATUS_OBJECT_NAME_COLLISION = 0xC0000035;
constexpr uint32_t STATUS_BAD_NETWORK_NAME = 0xC00000CC;

constexpr uint32_t FILE_ATTR_DIRECTORY = 0x00000010;
constexpr uint32_t FILE_ATTR_ARCHIVE = 0x00000020;

void wr16(uint8_t *p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v & 0xff);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
}
void wr32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xff);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xff);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}
void wr64(uint8_t *p, uint64_t v) {
  wr32(p, static_cast<uint32_t>(v & 0xffffffffu));
  wr32(p + 4, static_cast<uint32_t>(v >> 32));
}

std::string utf16le_to_utf8(const uint8_t *data, size_t byte_len) {
  std::string out;
  for (size_t i = 0; i + 1 < byte_len; i += 2) {
    uint16_t ch = rd16(data + i);
    if (ch == 0) {
      break;
    }
    if (ch < 0x80) {
      out.push_back(static_cast<char>(ch));
    } else if (ch < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
      out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
      out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
    }
  }
  return out;
}

std::vector<uint8_t> utf8_to_utf16le(const std::string &s) {
  std::vector<uint8_t> out;
  out.reserve(s.size() * 2);
  for (size_t i = 0; i < s.size();) {
    uint32_t cp = 0;
    uint8_t c = static_cast<uint8_t>(s[i]);
    if (c < 0x80) {
      cp = c;
      i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
      cp = ((c & 0x1F) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3F);
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
      cp = ((c & 0x0F) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3F) << 6) |
           (static_cast<uint8_t>(s[i + 2]) & 0x3F);
      i += 3;
    } else {
      cp = '?';
      i += 1;
    }
    out.push_back(static_cast<uint8_t>(cp & 0xff));
    out.push_back(static_cast<uint8_t>((cp >> 8) & 0xff));
  }
  return out;
}
#endif

std::mutex g_mu;
SmbConfig g_cfg{};
std::atomic<bool> g_running{false};
std::atomic<uint16_t> g_active_port{0};
std::atomic<uint32_t> g_active_clients{0};
std::atomic<uint64_t> g_bytes_sent{0};
std::atomic<uint64_t> g_bytes_recv{0};
std::string g_last_error;
int g_listen_fd = -1;
pthread_t g_accept_thread{};
bool g_accept_joinable = false;

std::vector<SmbShareInfo> enumerate_shares() {
  struct Cand {
    const char *name;
    const char *path;
  };
  static const Cand kCands[] = {
      {"data", "/data"},       {"user", "/user"},       {"usb0", "/mnt/usb0"},
      {"usb1", "/mnt/usb1"},   {"usb2", "/mnt/usb2"},   {"usb3", "/mnt/usb3"},
      {"ext0", "/mnt/ext0"},   {"ext1", "/mnt/ext1"},   {"ntfs0", "/mnt/ntfs0"},
  };
  std::vector<SmbShareInfo> out;
  for (const auto &c : kCands) {
    struct stat st {};
    if (::stat(c.path, &st) != 0 || !S_ISDIR(st.st_mode)) {
      continue;
    }
    SmbShareInfo info;
    info.name = c.name;
    info.path = c.path;
#if !defined(MAX_HOST_TEST)
    struct statfs sf {};
    if (::statfs(c.path, &sf) == 0) {
      info.free_bytes = static_cast<uint64_t>(sf.f_bavail) * sf.f_bsize;
      info.total_bytes = static_cast<uint64_t>(sf.f_blocks) * sf.f_bsize;
    }
#else
    struct statvfs sf {};
    if (::statvfs(c.path, &sf) == 0) {
      info.free_bytes = static_cast<uint64_t>(sf.f_bavail) * sf.f_frsize;
      info.total_bytes = static_cast<uint64_t>(sf.f_blocks) * sf.f_frsize;
    }
#endif
    out.push_back(std::move(info));
  }
  return out;
}

#if !defined(MAX_HOST_TEST)
struct OpenHandle {
  int fd = -1;
  bool is_dir = false;
  bool is_ipc = false;
  bool delete_on_close = false;
  bool enum_done = false;
  std::string host_path;
};

struct ClientSession {
  int sock = -1;
  uint32_t next_tree_id = 1;
  uint64_t next_file_id = 1;
  std::map<uint32_t, std::string> trees; // tree_id -> host_root (or "IPC$")
  std::map<uint64_t, OpenHandle> files;
};

bool recv_exact(int fd, uint8_t *buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = ::recv(fd, buf + got, len - got, 0);
    if (n <= 0) {
      return false;
    }
    got += static_cast<size_t>(n);
  }
  g_bytes_recv.fetch_add(len, std::memory_order_relaxed);
  return true;
}

bool send_nbss_frame(int fd, const std::vector<uint8_t> &payload) {
  uint8_t hdr[4];
  const uint32_t len = static_cast<uint32_t>(payload.size());
  hdr[0] = 0x00;
  hdr[1] = static_cast<uint8_t>((len >> 16) & 0xff);
  hdr[2] = static_cast<uint8_t>((len >> 8) & 0xff);
  hdr[3] = static_cast<uint8_t>(len & 0xff);
  if (::send(fd, hdr, 4, 0) != 4) {
    return false;
  }
  size_t sent = 0;
  while (sent < payload.size()) {
    ssize_t n = ::send(fd, payload.data() + sent, payload.size() - sent, 0);
    if (n <= 0) {
      return false;
    }
    sent += static_cast<size_t>(n);
  }
  g_bytes_sent.fetch_add(4 + payload.size(), std::memory_order_relaxed);
  return true;
}

void init_smb2_resp_hdr(std::vector<uint8_t> &resp, const Smb2Header &req,
                        uint32_t status_code, uint32_t tree_id,
                        uint64_t session_id) {
  resp.assign(64, 0);
  resp[0] = 0xFE;
  resp[1] = 'S';
  resp[2] = 'M';
  resp[3] = 'B';
  wr16(&resp[4], 64);
  wr32(&resp[8], status_code);
  wr16(&resp[12], req.command);
  wr16(&resp[14], 1); // credits granted
  wr32(&resp[16], 1); // SMB2_FLAGS_SERVER_TO_REDIR
  wr64(&resp[24], req.message_id);
  wr32(&resp[36], tree_id);
  wr64(&resp[40], session_id);
}

void send_smb2_error(int fd, const Smb2Header &req, uint32_t status_code,
                     uint32_t tree_id, uint64_t session_id) {
  std::vector<uint8_t> resp;
  init_smb2_resp_hdr(resp, req, status_code, tree_id, session_id);
  resp.resize(64 + 9, 0);
  wr16(&resp[64], 9);
  send_nbss_frame(fd, resp);
}

uint64_t unix_to_filetime(time_t t) {
  return (static_cast<uint64_t>(t) + 11644473600ULL) * 10000000ULL;
}

void handle_smb2_packet(ClientSession &cs, const uint8_t *pkt, size_t len) {
  Smb2Header req;
  if (!parse_smb2_header(pkt, len, req)) {
    return;
  }
  const uint8_t *body = pkt + 64;
  const size_t body_len = len - 64;
  std::vector<uint8_t> resp;

  switch (req.command) {
  case SMB2_NEGOTIATE: {
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, 0, 0);
    resp.resize(64 + 65, 0);
    wr16(&resp[64], 65);
    wr16(&resp[66], 0x0001); // signing enabled (not required)
    wr16(&resp[68], 0x0210); // SMB 2.1
    wr32(&resp[72 + 20], 0x00000007); // capabilities
    wr32(&resp[72 + 24], 1024 * 1024); // max transact
    wr32(&resp[72 + 28], 1024 * 1024); // max read
    wr32(&resp[72 + 32], 1024 * 1024); // max write
    wr64(&resp[72 + 36], unix_to_filetime(std::time(nullptr)));
    wr16(&resp[72 + 56], 128);
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_SESSION_SETUP: {
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, 0, 1);
    resp.resize(64 + 9, 0);
    wr16(&resp[64], 9);
    wr16(&resp[66], 0x0001); // SMB2_SESSION_FLAG_IS_GUEST
    wr16(&resp[68], 72);
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_LOGOFF:
  case SMB2_TREE_DISCONNECT:
  case SMB2_ECHO: {
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 4, 0);
    wr16(&resp[64], 4);
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_TREE_CONNECT: {
    if (body_len < 8) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, 0, req.session_id);
      break;
    }
    uint16_t path_off = rd16(body + 4);
    uint16_t path_len = rd16(body + 6);
    if (path_off < 64 || static_cast<size_t>(path_off) + path_len > len) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, 0, req.session_id);
      break;
    }
    std::string unc = utf16le_to_utf8(pkt + path_off, path_len);
    size_t last_sl = unc.find_last_of("\\/");
    std::string share_name =
        (last_sl == std::string::npos) ? unc : unc.substr(last_sl + 1);
    std::string share_lower = share_name;
    std::transform(share_lower.begin(), share_lower.end(), share_lower.begin(),
                   ::tolower);

    std::string host_root;
    uint8_t share_type = 0x01; // DISK
    if (share_lower == "ipc$") {
      host_root = "IPC$";
      share_type = 0x02; // PIPE
    } else {
      for (const auto &s : enumerate_shares()) {
        if (s.name == share_lower) {
          host_root = s.path;
          break;
        }
      }
    }
    if (host_root.empty()) {
      send_smb2_error(cs.sock, req, STATUS_BAD_NETWORK_NAME, 0, req.session_id);
      break;
    }
    uint32_t tid = cs.next_tree_id++;
    cs.trees[tid] = host_root;
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, tid, req.session_id);
    resp.resize(64 + 16, 0);
    wr16(&resp[64], 16);
    resp[66] = share_type;
    wr32(&resp[76], 0x001F01FF); // maximal access
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_CREATE: {
    auto it = cs.trees.find(req.tree_id);
    if (it == cs.trees.end() || body_len < 56) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    if (it->second == "IPC$") {
      uint64_t fid = cs.next_file_id++;
      cs.files[fid] = {-1, false, true, false, false, ""};
      init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
      resp.resize(64 + 89, 0);
      wr16(&resp[64], 89);
      wr32(&resp[68], 1);
      wr64(&resp[128], fid);
      send_nbss_frame(cs.sock, resp);
      break;
    }
    uint32_t create_disp = rd32(body + 36);
    uint32_t create_opts = rd32(body + 40);
    uint16_t name_off = rd16(body + 44);
    uint16_t name_len = rd16(body + 46);
    std::string rel;
    if (name_len > 0 && name_off >= 64 &&
        static_cast<size_t>(name_off) + name_len <= len) {
      rel = utf16le_to_utf8(pkt + name_off, name_len);
    }
    std::string full = resolve_share_relpath(it->second, rel);
    if (full.empty()) {
      send_smb2_error(cs.sock, req, STATUS_ACCESS_DENIED, req.tree_id,
                      req.session_id);
      break;
    }
    struct stat st {};
    bool exists = (::stat(full.c_str(), &st) == 0);
    bool want_dir = (create_opts & 0x00000001u) != 0;

    if (!exists) {
      if (create_disp == 1 /*FILE_OPEN*/ || create_disp == 4 /*FILE_OVERWRITE*/) {
        send_smb2_error(cs.sock, req, STATUS_OBJECT_NAME_NOT_FOUND, req.tree_id,
                        req.session_id);
        break;
      }
      if (want_dir) {
        if (::mkdir(full.c_str(), 0777) != 0) {
          send_smb2_error(cs.sock, req, STATUS_ACCESS_DENIED, req.tree_id,
                          req.session_id);
          break;
        }
      } else {
        int fd = ::open(full.c_str(), O_RDWR | O_CREAT, 0666);
        if (fd < 0) {
          send_smb2_error(cs.sock, req, STATUS_ACCESS_DENIED, req.tree_id,
                          req.session_id);
          break;
        }
        ::close(fd);
      }
      ::stat(full.c_str(), &st);
    } else if (create_disp == 2 /*FILE_CREATE*/) {
      send_smb2_error(cs.sock, req, STATUS_OBJECT_NAME_COLLISION, req.tree_id,
                      req.session_id);
      break;
    }

    OpenHandle oh;
    oh.is_dir = S_ISDIR(st.st_mode);
    oh.host_path = full;
    if (!oh.is_dir) {
      int flags = O_RDWR;
      if (create_disp == 4 || create_disp == 5) {
        flags |= O_TRUNC;
      }
      oh.fd = ::open(full.c_str(), flags);
      if (oh.fd < 0) {
        oh.fd = ::open(full.c_str(), O_RDONLY);
      }
      if (oh.fd < 0) {
        send_smb2_error(cs.sock, req, STATUS_ACCESS_DENIED, req.tree_id,
                        req.session_id);
        break;
      }
    }
    uint64_t fid = cs.next_file_id++;
    cs.files[fid] = oh;

    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 89, 0);
    wr16(&resp[64], 89);
    wr32(&resp[68], 1);
    wr64(&resp[72], unix_to_filetime(st.st_ctime));
    wr64(&resp[80], unix_to_filetime(st.st_atime));
    wr64(&resp[88], unix_to_filetime(st.st_mtime));
    wr64(&resp[96], unix_to_filetime(st.st_mtime));
    wr64(&resp[104], static_cast<uint64_t>(st.st_size));
    wr64(&resp[112], static_cast<uint64_t>(st.st_size));
    wr32(&resp[120], oh.is_dir ? FILE_ATTR_DIRECTORY : FILE_ATTR_ARCHIVE);
    wr64(&resp[128], fid);
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_CLOSE: {
    uint64_t fid = (body_len >= 24) ? rd64(body + 8) : 0;
    auto fit = cs.files.find(fid);
    struct stat st {};
    if (fit != cs.files.end()) {
      if (!fit->second.host_path.empty()) {
        ::stat(fit->second.host_path.c_str(), &st);
      }
      if (fit->second.fd >= 0) {
        ::close(fit->second.fd);
      }
      if (fit->second.delete_on_close && !fit->second.host_path.empty()) {
        if (fit->second.is_dir) {
          ::rmdir(fit->second.host_path.c_str());
        } else {
          ::unlink(fit->second.host_path.c_str());
        }
      }
      cs.files.erase(fit);
    }
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 60, 0);
    wr16(&resp[64], 60);
    wr64(&resp[112], static_cast<uint64_t>(st.st_size));
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_FLUSH: {
    uint64_t fid = (body_len >= 24) ? rd64(body + 8) : 0;
    auto fit = cs.files.find(fid);
    if (fit != cs.files.end() && fit->second.fd >= 0) {
      ::fsync(fit->second.fd);
    }
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 4, 0);
    wr16(&resp[64], 4);
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_READ: {
    if (body_len < 48) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    uint32_t rd_len = std::min<uint32_t>(rd32(body + 4), 1024 * 1024);
    uint64_t offset = rd64(body + 8);
    uint64_t fid = rd64(body + 16);
    auto fit = cs.files.find(fid);
    if (fit == cs.files.end() || fit->second.fd < 0) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    std::vector<uint8_t> data(rd_len);
    ssize_t n = ::pread(fit->second.fd, data.data(), rd_len,
                        static_cast<off_t>(offset));
    if (n <= 0) {
      send_smb2_error(cs.sock, req, STATUS_END_OF_FILE, req.tree_id,
                      req.session_id);
      break;
    }
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 16 + static_cast<size_t>(n), 0);
    wr16(&resp[64], 17);
    resp[66] = 80; // data offset from SMB2 header
    wr32(&resp[68], static_cast<uint32_t>(n));
    std::memcpy(&resp[80], data.data(), static_cast<size_t>(n));
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_WRITE: {
    if (body_len < 48) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    uint16_t data_off = rd16(body + 2);
    uint32_t wr_len = rd32(body + 4);
    uint64_t offset = rd64(body + 8);
    uint64_t fid = rd64(body + 16);
    auto fit = cs.files.find(fid);
    if (fit == cs.files.end() || fit->second.fd < 0 || data_off < 64 ||
        static_cast<size_t>(data_off) + wr_len > len) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    ssize_t n = ::pwrite(fit->second.fd, pkt + data_off, wr_len,
                         static_cast<off_t>(offset));
    if (n < 0) {
      send_smb2_error(cs.sock, req, STATUS_ACCESS_DENIED, req.tree_id,
                      req.session_id);
      break;
    }
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 16, 0);
    wr16(&resp[64], 17);
    wr32(&resp[68], static_cast<uint32_t>(n));
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_QUERY_DIRECTORY: {
    if (body_len < 32) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    uint8_t info_cls = body[2];
    uint8_t flags = body[3];
    uint64_t fid = rd64(body + 8);
    auto fit = cs.files.find(fid);
    if (fit == cs.files.end() || !fit->second.is_dir) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    if (flags & 0x02 /*RESTART*/) {
      fit->second.enum_done = false;
    }
    if (fit->second.enum_done) {
      send_smb2_error(cs.sock, req, STATUS_NO_MORE_FILES, req.tree_id,
                      req.session_id);
      break;
    }
    DIR *d = ::opendir(fit->second.host_path.c_str());
    if (!d) {
      send_smb2_error(cs.sock, req, STATUS_ACCESS_DENIED, req.tree_id,
                      req.session_id);
      break;
    }
    std::vector<uint8_t> out_buf;
    size_t prev_off = 0;
    bool first = true;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr && out_buf.size() < 512 * 1024) {
      std::string nm(ent->d_name);
      std::string full = fit->second.host_path + "/" + nm;
      struct stat st {};
      if (::stat(full.c_str(), &st) != 0) {
        continue;
      }
      std::vector<uint8_t> u16 = utf8_to_utf16le(nm);
      size_t hdr_sz = (info_cls == 0x25 /*FileIdBothDirectoryInformation*/) ? 104 : 64;
      if (info_cls == 0x03 /*FileBothDirectoryInformation*/) hdr_sz = 94;
      size_t rec_len = (hdr_sz + u16.size() + 7) & ~7ULL;
      size_t cur_off = out_buf.size();
      if (!first) {
        wr32(&out_buf[prev_off], static_cast<uint32_t>(cur_off - prev_off));
      }
      first = false;
      prev_off = cur_off;
      out_buf.resize(cur_off + rec_len, 0);
      uint8_t *r = &out_buf[cur_off];
      wr64(r + 8, unix_to_filetime(st.st_ctime));
      wr64(r + 16, unix_to_filetime(st.st_atime));
      wr64(r + 24, unix_to_filetime(st.st_mtime));
      wr64(r + 32, unix_to_filetime(st.st_mtime));
      wr64(r + 40, S_ISDIR(st.st_mode) ? 0ULL : static_cast<uint64_t>(st.st_size));
      wr64(r + 48, S_ISDIR(st.st_mode) ? 0ULL : static_cast<uint64_t>(st.st_size));
      wr32(r + 56, S_ISDIR(st.st_mode) ? FILE_ATTR_DIRECTORY : FILE_ATTR_ARCHIVE);
      wr32(r + 60, static_cast<uint32_t>(u16.size()));
      std::memcpy(r + hdr_sz, u16.data(), u16.size());
    }
    ::closedir(d);
    fit->second.enum_done = true;

    if (out_buf.empty()) {
      send_smb2_error(cs.sock, req, STATUS_NO_MORE_FILES, req.tree_id,
                      req.session_id);
      break;
    }
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 8 + out_buf.size(), 0);
    wr16(&resp[64], 9);
    wr16(&resp[66], 72);
    wr32(&resp[68], static_cast<uint32_t>(out_buf.size()));
    std::memcpy(&resp[72], out_buf.data(), out_buf.size());
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_QUERY_INFO: {
    if (body_len < 40) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    uint8_t info_type = body[2];
    uint8_t info_cls = body[3];
    uint64_t fid = rd64(body + 24);
    auto fit = cs.files.find(fid);
    if (fit == cs.files.end()) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    std::vector<uint8_t> info;
    if (info_type == 0x02 /*FS*/ && (info_cls == 0x03 || info_cls == 0x07)) {
      struct statfs sf {};
      ::statfs(fit->second.host_path.c_str(), &sf);
      info.resize((info_cls == 0x07) ? 32 : 24, 0);
      wr64(&info[0], static_cast<uint64_t>(sf.f_blocks));
      wr64(&info[8], static_cast<uint64_t>(sf.f_bavail));
      if (info_cls == 0x07) {
        wr64(&info[16], static_cast<uint64_t>(sf.f_bavail));
        wr32(&info[24], 1);
        wr32(&info[28], static_cast<uint32_t>(sf.f_bsize));
      } else {
        wr32(&info[16], 1);
        wr32(&info[20], static_cast<uint32_t>(sf.f_bsize));
      }
    } else {
      struct stat st {};
      ::stat(fit->second.host_path.c_str(), &st);
      info.resize(40, 0);
      wr64(&info[0], unix_to_filetime(st.st_ctime));
      wr64(&info[8], unix_to_filetime(st.st_atime));
      wr64(&info[16], unix_to_filetime(st.st_mtime));
      wr64(&info[24], unix_to_filetime(st.st_mtime));
      wr32(&info[32], fit->second.is_dir ? FILE_ATTR_DIRECTORY : FILE_ATTR_ARCHIVE);
    }
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 8 + info.size(), 0);
    wr16(&resp[64], 9);
    wr16(&resp[66], 72);
    wr32(&resp[68], static_cast<uint32_t>(info.size()));
    std::memcpy(&resp[72], info.data(), info.size());
    send_nbss_frame(cs.sock, resp);
    break;
  }
  case SMB2_SET_INFO: {
    if (body_len < 32) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    uint8_t info_cls = body[3];
    uint16_t buf_off = rd16(body + 8);
    uint32_t buf_len = rd32(body + 4);
    uint64_t fid = rd64(body + 16);
    auto fit = cs.files.find(fid);
    if (fit == cs.files.end()) {
      send_smb2_error(cs.sock, req, STATUS_INVALID_PARAMETER, req.tree_id,
                      req.session_id);
      break;
    }
    if (info_cls == 13 /*FileDispositionInformation*/ && buf_len >= 1 &&
        buf_off >= 64 && static_cast<size_t>(buf_off) + 1 <= len) {
      fit->second.delete_on_close = (pkt[buf_off] != 0);
    }
    init_smb2_resp_hdr(resp, req, STATUS_SUCCESS, req.tree_id, req.session_id);
    resp.resize(64 + 2, 0);
    wr16(&resp[64], 2);
    send_nbss_frame(cs.sock, resp);
    break;
  }
  default:
    send_smb2_error(cs.sock, req, STATUS_NOT_IMPLEMENTED, req.tree_id,
                    req.session_id);
    break;
  }
}

void *client_worker(void *arg) {
  int fd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  g_active_clients.fetch_add(1, std::memory_order_relaxed);
  ClientSession cs;
  cs.sock = fd;

  std::vector<uint8_t> pkt;
  while (g_running.load(std::memory_order_acquire)) {
    uint8_t nbss[4];
    if (!recv_exact(fd, nbss, 4)) {
      break;
    }
    uint32_t plen = (static_cast<uint32_t>(nbss[1]) << 16) |
                    (static_cast<uint32_t>(nbss[2]) << 8) |
                    static_cast<uint32_t>(nbss[3]);
    if (plen == 0 || plen > 8 * 1024 * 1024) {
      break;
    }
    pkt.resize(plen);
    if (!recv_exact(fd, pkt.data(), plen)) {
      break;
    }
    handle_smb2_packet(cs, pkt.data(), pkt.size());
  }

  for (auto &kv : cs.files) {
    if (kv.second.fd >= 0) {
      ::close(kv.second.fd);
    }
  }
  ::close(fd);
  g_active_clients.fetch_sub(1, std::memory_order_relaxed);
  return nullptr;
}

void *accept_worker(void *arg) {
  (void)arg;
  while (g_running.load(std::memory_order_acquire)) {
    int lfd = g_listen_fd;
    if (lfd < 0) {
      break;
    }
    struct sockaddr_in cli {};
    socklen_t clen = sizeof(cli);
    int cfd = ::accept(lfd, reinterpret_cast<struct sockaddr *>(&cli), &clen);
    if (cfd < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    pthread_t cth{};
    if (max::daemon::pthread_create_with_stack(
            &cth, client_worker,
            reinterpret_cast<void *>(static_cast<intptr_t>(cfd)),
            max::daemon::kDefaultWorkerStackBytes, true) != 0) {
      ::close(cfd);
    }
  }
  return nullptr;
}
#endif

} // namespace

bool parse_smb2_header(const uint8_t *buf, size_t len, Smb2Header &out) {
  if (!buf || len < 64) {
    return false;
  }
  if (buf[0] != 0xFE || buf[1] != 'S' || buf[2] != 'M' || buf[3] != 'B') {
    return false;
  }
  out.structure_size = rd16(buf + 4);
  if (out.structure_size != 64) {
    return false;
  }
  out.credit_charge = rd16(buf + 6);
  out.status = rd32(buf + 8);
  out.command = rd16(buf + 12);
  out.credits = rd16(buf + 14);
  out.flags = rd32(buf + 16);
  out.next_command = rd32(buf + 20);
  out.message_id = rd64(buf + 24);
  out.reserved = rd32(buf + 32);
  out.tree_id = rd32(buf + 36);
  out.session_id = rd64(buf + 40);
  return true;
}

std::string resolve_share_relpath(const std::string &share_root,
                                  const std::string &smb_rel_utf8) {
  if (share_root.empty()) {
    return "";
  }
  std::string norm = smb_rel_utf8;
  for (char &c : norm) {
    if (c == '\\') {
      c = '/';
    }
  }
  std::vector<std::string> parts;
  size_t i = 0;
  while (i < norm.size()) {
    while (i < norm.size() && norm[i] == '/') {
      i++;
    }
    size_t j = norm.find('/', i);
    if (j == std::string::npos) {
      j = norm.size();
    }
    std::string seg = norm.substr(i, j - i);
    i = j;
    if (seg.empty() || seg == ".") {
      continue;
    }
    if (seg == "..") {
      return "";
    }
    parts.push_back(std::move(seg));
  }
  std::string out = share_root;
  for (const auto &p : parts) {
    if (out.back() != '/') {
      out.push_back('/');
    }
    out += p;
  }
  return out;
}

bool start(uint16_t preferred_port, std::string *err_out) {
#if defined(MAX_HOST_TEST)
  std::lock_guard<std::mutex> lk(g_mu);
  g_cfg.enabled = true;
  g_cfg.port = preferred_port;
  g_active_port.store(preferred_port, std::memory_order_release);
  g_running.store(true, std::memory_order_release);
  (void)err_out;
  return true;
#else
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_running.load(std::memory_order_acquire)) {
    return true;
  }
  const uint16_t try_ports[2] = {preferred_port,
                                 preferred_port == 445 ? uint16_t(1445)
                                                       : preferred_port};
  int lfd = -1;
  uint16_t bound_port = 0;
  for (int i = 0; i < 2; i++) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      continue;
    }
    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(try_ports[i]);
    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) ==
            0 &&
        ::listen(fd, 16) == 0) {
      lfd = fd;
      bound_port = try_ports[i];
      break;
    }
    ::close(fd);
    if (try_ports[0] == try_ports[1]) {
      break;
    }
  }
  if (lfd < 0) {
    g_last_error = "Failed to bind SMB port (445/1445)";
    if (err_out) *err_out = g_last_error;
    return false;
  }
  g_listen_fd = lfd;
  g_active_port.store(bound_port, std::memory_order_release);
  g_cfg.enabled = true;
  g_cfg.port = preferred_port;
  g_last_error.clear();
  g_running.store(true, std::memory_order_release);
  if (max::daemon::pthread_create_with_stack(&g_accept_thread, accept_worker,
                                             nullptr) != 0) {
    g_running.store(false, std::memory_order_release);
    ::close(g_listen_fd);
    g_listen_fd = -1;
    g_last_error = "Failed to spawn SMB accept thread";
    if (err_out) *err_out = g_last_error;
    return false;
  }
  g_accept_joinable = true;
  LOG_INFO("[smb] SMB2 server listening on port %u",
           static_cast<unsigned>(bound_port));
  return true;
#endif
}

void stop() {
  pthread_t th{};
  bool join = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_running.store(false, std::memory_order_release);
    g_cfg.enabled = false;
    if (g_listen_fd >= 0) {
      ::shutdown(g_listen_fd, SHUT_RDWR);
      ::close(g_listen_fd);
      g_listen_fd = -1;
    }
    g_active_port.store(0, std::memory_order_release);
    if (g_accept_joinable) {
      th = g_accept_thread;
      g_accept_joinable = false;
      join = true;
    }
  }
  if (join) {
    ::pthread_join(th, nullptr);
  }
}

void set_config(const SmbConfig &cfg) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_cfg = cfg;
}

SmbStatus status() {
  std::lock_guard<std::mutex> lk(g_mu);
  SmbStatus s;
  s.running = g_running.load(std::memory_order_acquire);
  s.active_port = g_active_port.load(std::memory_order_acquire);
  s.active_clients = g_active_clients.load(std::memory_order_relaxed);
  s.bytes_sent = g_bytes_sent.load(std::memory_order_relaxed);
  s.bytes_received = g_bytes_recv.load(std::memory_order_relaxed);
  s.last_error = g_last_error;
  s.config = g_cfg;
  s.shares = enumerate_shares();
  return s;
}

} // namespace max::daemon::smb
