#include "fs_store.hpp"

extern "C" {
#include "sha256.h"
}

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace max::daemon::fs_store {

bool is_protected_system_path(const std::string &path) {
  char resolved[PATH_MAX]{};
  std::string norm = path;
  if (::realpath(path.c_str(), resolved) != nullptr) {
    norm = resolved;
  } else {
    const size_t slash = path.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
      if (::realpath(path.substr(0, slash).c_str(), resolved) != nullptr)
        norm = std::string(resolved) + "/" + path.substr(slash + 1);
    }
  }
  static constexpr const char *kProtected[] = {
      "/system", "/system_ex", "/preinst", "/preinst2", "/dev", "/proc",
      "/data/MaxHEN/maxhen.elf", "/data/MaxHEN/daemon.elf"};
  for (const char *p : kProtected) {
    const size_t len = std::strlen(p);
    if (::strcasecmp(norm.c_str(), p) == 0 ||
        (norm.size() > len && ::strncasecmp(norm.c_str(), p, len) == 0 &&
         norm[len] == '/')) {
      return true;
    }
  }
  return false;
}

uint64_t fnv1a_bytes(const void *data, size_t len) {
  const uint8_t *p = static_cast<const uint8_t *>(data);
  uint64_t h = 14695981039346656037ULL;
  for (size_t i = 0; i < len; ++i) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

std::string fnv1a_hex(uint64_t h) {
  char buf[20];
  std::snprintf(buf, sizeof(buf), "%016llx",
                static_cast<unsigned long long>(h));
  return std::string(buf);
}

bool fnv1a_file(const std::string &path, uint64_t &out_hash,
                uint64_t &out_size) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return false;
  }
  out_size = static_cast<uint64_t>(st.st_size);
  uint64_t h = 14695981039346656037ULL;
  uint8_t buf[16384];
  ssize_t r = 0;
  while ((r = ::read(fd, buf, sizeof(buf))) > 0) {
    for (ssize_t i = 0; i < r; ++i) {
      h ^= buf[i];
      h *= 1099511628211ULL;
    }
  }
  ::close(fd);
  if (r < 0)
    return false;
  out_hash = h;
  return true;
}

bool sha256_file_hex(const std::string &path, std::string &out_hex) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  SHA256_CTX ctx{};
  sha256_init(&ctx);
  uint8_t buf[32768];
  ssize_t n = 0;
  while ((n = ::read(fd, buf, sizeof(buf))) > 0)
    sha256_update(&ctx, buf, static_cast<size_t>(n));
  ::close(fd);
  if (n < 0)
    return false;
  uint8_t dig[32]{};
  sha256_final(&ctx, dig);
  static constexpr char kHex[] = "0123456789abcdef";
  out_hex.resize(64);
  for (int i = 0; i < 32; ++i) {
    out_hex[i * 2] = kHex[(dig[i] >> 4) & 0xF];
    out_hex[i * 2 + 1] = kHex[dig[i] & 0xF];
  }
  return true;
}

HttpByteRange parse_http_byte_range(const std::string &range_header,
                                    uint64_t total_size) {
  HttpByteRange res{};
  if (range_header.empty())
    return res;
  res.present = true;
  if (total_size == 0)
    return res;
  const size_t eq = range_header.find("bytes=");
  if (eq == std::string::npos)
    return res;
  std::string spec = range_header.substr(eq + 6);
  const size_t comma = spec.find(',');
  if (comma != std::string::npos)
    spec.resize(comma);
  const size_t dash = spec.find('-');
  if (dash == std::string::npos)
    return res;
  const std::string s_part = spec.substr(0, dash);
  const std::string e_part = spec.substr(dash + 1);
  if (s_part.empty()) {
    if (e_part.empty())
      return res;
    const uint64_t suf = std::strtoull(e_part.c_str(), nullptr, 10);
    if (suf == 0)
      return res;
    res.start = (suf >= total_size) ? 0 : (total_size - suf);
    res.end = total_size - 1;
    res.valid = true;
    return res;
  }
  res.start = std::strtoull(s_part.c_str(), nullptr, 10);
  if (res.start >= total_size)
    return res;
  if (e_part.empty()) {
    res.end = total_size - 1;
  } else {
    res.end = std::strtoull(e_part.c_str(), nullptr, 10);
    if (res.end >= total_size)
      res.end = total_size - 1;
  }
  res.valid = (res.start <= res.end);
  return res;
}

FsTextReadResult read_text_file(const std::string &path, size_t max_bytes) {
  FsTextReadResult res{};
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    res.http_status = 404;
    res.error = "File not found";
    return res;
  }
  const uint64_t sz = static_cast<uint64_t>(st.st_size);
  if (sz > max_bytes) {
    res.http_status = 413;
    res.error = "File too large for text editor";
    return res;
  }
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    res.http_status = 500;
    res.error = "Cannot open file";
    return res;
  }
  res.content.resize(static_cast<size_t>(sz));
  size_t off = 0;
  while (off < res.content.size()) {
    const ssize_t r =
        ::read(fd, &res.content[off], res.content.size() - off);
    if (r <= 0)
      break;
    off += static_cast<size_t>(r);
  }
  ::close(fd);
  if (off != res.content.size()) {
    res.http_status = 500;
    res.content.clear();
    res.error = "Read failed";
    return res;
  }
  res.ok = true;
  res.size = sz;
  res.etag = fnv1a_hex(fnv1a_bytes(res.content.data(), res.content.size()));
  return res;
}

FsTextWriteResult write_text_file_optimistic(const std::string &path,
                                             const std::string &content,
                                             const std::string &expected_etag) {
  FsTextWriteResult res{};
  if (!expected_etag.empty()) {
    uint64_t h = 0, cur_sz = 0;
    if (fnv1a_file(path, h, cur_sz) && fnv1a_hex(h) != expected_etag) {
      res.http_status = 409;
      res.error = "File changed on disk since opened";
      return res;
    }
  }
  const std::string tmp = path + ".tmp";
  const int fd = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (fd < 0) {
    res.http_status = 500;
    res.error = "Cannot open temp file for write";
    return res;
  }
  size_t off = 0;
  bool ok = true;
  while (off < content.size()) {
    const ssize_t w = ::write(fd, content.data() + off, content.size() - off);
    if (w <= 0) {
      ok = false;
      break;
    }
    off += static_cast<size_t>(w);
  }
  ::close(fd);
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    (void)::unlink(tmp.c_str());
    res.http_status = 500;
    res.error = "Failed saving file";
    return res;
  }
  res.ok = true;
  res.size = content.size();
  res.etag = fnv1a_hex(fnv1a_bytes(content.data(), content.size()));
  return res;
}

} // namespace max::daemon::fs_store
