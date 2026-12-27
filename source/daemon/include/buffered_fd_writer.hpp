/* Copyright (C) 2026 MaxHEN / ps5-direct-transfer contributors
 *
 * 4 MiB double-buffered asynchronous fd writer.
 * PS5 /data writes incur multi-millisecond per-syscall overhead regardless of
 * size; coalescing network receives into 4 MiB blocks and overlapping disk
 * writes with socket recv() maximizes Gigabit throughput.
 */
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace max::daemon {

class BufferedFdWriter {
public:
  static constexpr size_t kBlockBytes = 4u * 1024u * 1024u;

  explicit BufferedFdWriter(int fd);
  ~BufferedFdWriter();

  BufferedFdWriter(const BufferedFdWriter &) = delete;
  BufferedFdWriter &operator=(const BufferedFdWriter &) = delete;

  /** Append bytes to the front buffer, flushing 4 MiB blocks asynchronously. */
  bool write(const void *data, size_t len);

  /** Flush any buffered tail bytes and wait for the background writer to finish. */
  bool flush();

  int last_errno() const noexcept { return err_; }

private:
  void writer_loop();
  bool submit_front_buffer();

  int fd_ = -1;
  std::vector<char> bufs_[2];
  int front_idx_ = 0;
  size_t front_used_ = 0;

  std::mutex mu_;
  std::condition_variable cv_;
  const char *pending_ptr_ = nullptr;
  size_t pending_len_ = 0;
  int err_ = 0;
  bool quit_ = false;
  bool finished_ = false;
  std::thread thread_;
};

} // namespace max::daemon
