/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Tier 1A: /dev/dce scanout counter (V-sync capped).
 * Follows PHU Games Tools by ArkSama (https://github.com/ArkSama).
 */
#pragma once

#include <cstdint>

namespace max {
namespace fps {

enum class DceSampleStatus : uint8_t {
  NotAttempted,
  Ok,
  InvalidArgument,
  Unavailable,
  OpenFailed,
  IoctlFailed,
};

const char *dce_sample_status_name(DceSampleStatus status);

class DceSource {
public:
  using OpenFn = int (*)(const char *path, int flags);
  using CloseFn = int (*)(int fd);
  using IoctlFn = int (*)(int fd, unsigned long request, void *arg);

  DceSource() = default;
  DceSource(OpenFn open_fn, CloseFn close_fn, IoctlFn ioctl_fn)
      : open_fn_(open_fn), close_fn_(close_fn), ioctl_fn_(ioctl_fn) {}
  DceSource(const DceSource &) = delete;
  DceSource &operator=(const DceSource &) = delete;
  ~DceSource();

  /** Inject an ioctl adapter (e.g. ShellUI external_symbols ioctl or test mock). */
  void set_ioctl_fn(IoctlFn fn) { ioctl_fn_ = fn; }

  /** Open /dev/dce. False if the node is missing or MAC-denied. */
  bool open();
  void close();
  bool is_open() const { return fd_ >= 0; }
  /** Session-level fail: do not retry open every tick. */
  bool unavailable() const { return unavailable_; }
  int last_errno() const { return last_errno_; }
  const char *request_abi_name() const;

  /** Read the current flip count. False on ioctl error. */
  bool sample(uint64_t *count, DceSampleStatus *status = nullptr);

private:
  OpenFn open_fn_ = nullptr;
  CloseFn close_fn_ = nullptr;
  IoctlFn ioctl_fn_ = nullptr;
  int fd_ = -1;
  int last_errno_ = 0;
  uint8_t request_abi_ = 0;
  bool unavailable_ = false;
  bool logged_fail_ = false;
  bool logged_abi_ = false;
};

} // namespace fps
} // namespace max
