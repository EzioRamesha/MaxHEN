/* Copyright (C) 2026 MaxHEN / ps5-direct-transfer contributors */
#include "buffered_fd_writer.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace max::daemon {
namespace {

bool write_all(int fd, const char *p, size_t n, int &out_err) noexcept {
  size_t off = 0;
  while (off < n) {
    const ssize_t w = ::write(fd, p + off, n - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      out_err = errno;
      return false;
    }
    if (w == 0) {
      out_err = EIO;
      return false;
    }
    off += static_cast<size_t>(w);
  }
  return true;
}

} // namespace

BufferedFdWriter::BufferedFdWriter(int fd) : fd_(fd) {
  bufs_[0].resize(kBlockBytes);
  bufs_[1].resize(kBlockBytes);
  thread_ = std::thread(&BufferedFdWriter::writer_loop, this);
}

BufferedFdWriter::~BufferedFdWriter() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    quit_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable())
    thread_.join();
}

void BufferedFdWriter::writer_loop() {
  std::unique_lock<std::mutex> lock(mu_);
  for (;;) {
    cv_.wait(lock, [&] { return pending_ptr_ != nullptr || quit_; });
    if (!pending_ptr_)
      break;
    const char *ptr = pending_ptr_;
    const size_t len = pending_len_;
    lock.unlock();

    int write_err = 0;
    const bool ok = write_all(fd_, ptr, len, write_err);

    lock.lock();
    if (!ok && err_ == 0)
      err_ = write_err;
    pending_ptr_ = nullptr;
    pending_len_ = 0;
    cv_.notify_all();
  }
}

bool BufferedFdWriter::submit_front_buffer() {
  if (front_used_ == 0)
    return err_ == 0;
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait(lock, [&] { return pending_ptr_ == nullptr; });
  if (err_ != 0) {
    front_used_ = 0;
    return false;
  }
  pending_ptr_ = bufs_[front_idx_].data();
  pending_len_ = front_used_;
  front_used_ = 0;
  front_idx_ ^= 1;
  cv_.notify_all();
  return true;
}

bool BufferedFdWriter::write(const void *data, size_t len) {
  if (finished_ || !data)
    return false;
  const auto *src = static_cast<const char *>(data);
  size_t off = 0;
  while (off < len) {
    const size_t space = kBlockBytes - front_used_;
    const size_t take = std::min(space, len - off);
    std::memcpy(bufs_[front_idx_].data() + front_used_, src + off, take);
    front_used_ += take;
    off += take;
    if (front_used_ == kBlockBytes) {
      if (!submit_front_buffer())
        return false;
    }
  }
  return true;
}

bool BufferedFdWriter::flush() {
  if (finished_)
    return err_ == 0;
  finished_ = true;
  if (!submit_front_buffer())
    return false;
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait(lock, [&] { return pending_ptr_ == nullptr; });
  quit_ = true;
  lock.unlock();
  cv_.notify_all();
  if (thread_.joinable())
    thread_.join();
  return err_ == 0;
}

} // namespace max::daemon
