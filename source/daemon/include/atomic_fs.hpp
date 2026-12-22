/* Copyright (C) 2026 MaxHEN
 *
 * Crash-safe atomic file writer: temp file -> fsync(fd) -> rename -> fsync(dir).
 */
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>

namespace max::daemon {

inline bool atomic_write_file(const std::string &path, const void *data,
                              size_t len, int mode = 0644) {
  if (path.empty())
    return false;
  const std::string tmp =
      path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0)
    return false;

  const auto *ptr = static_cast<const char *>(data);
  size_t off = 0;
  while (off < len) {
    const ssize_t w = ::write(fd, ptr + off, len - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      ::close(fd);
      (void)::unlink(tmp.c_str());
      return false;
    }
    off += static_cast<size_t>(w);
  }
  (void)::fsync(fd);
  if (::close(fd) != 0) {
    (void)::unlink(tmp.c_str());
    return false;
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    (void)::unlink(tmp.c_str());
    return false;
  }

  const size_t slash = path.find_last_of('/');
  const std::string dir = (slash == std::string::npos) ? "." : path.substr(0, slash);
  const int dfd = ::open(dir.empty() ? "/" : dir.c_str(), O_RDONLY);
  if (dfd >= 0) {
    (void)::fsync(dfd);
    ::close(dfd);
  }
  return true;
}

inline bool atomic_write_string(const std::string &path, std::string_view text,
                                int mode = 0644) {
  return atomic_write_file(path, text.data(), text.size(), mode);
}

} // namespace max::daemon
