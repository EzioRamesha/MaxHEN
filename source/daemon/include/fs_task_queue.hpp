#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <pthread.h>
#include <string>
#include <string_view>
#include <vector>

namespace max::daemon::http {

enum class FsTaskOp : uint8_t {
  None = 0,
  Copy = 1,
  Move = 2,
  Delete = 3,
  Zip = 4,
  Unzip = 5,
  UrlDl = 6,
  Custom = 7,
};

bool parse_fs_task_op(std::string_view s, FsTaskOp &out);
const char *fs_task_op_name(FsTaskOp op);

struct FsTaskItem {
  std::string from;
  std::string to;
  std::string password;
  bool delete_after = false;
  uint64_t split_bytes = 0;
  std::function<bool(std::string &err)> custom_fn;
};

struct FsTaskSnapshot {
  bool active = false;
  FsTaskOp op = FsTaskOp::None;
  uint64_t total_bytes = 0;
  uint64_t done_bytes = 0;
  uint64_t total_files = 0;
  uint64_t done_files = 0;
  std::string current_file;
  std::string error;
  bool ok = true;
  uint64_t start_ns = 0;
  uint64_t speed_bps = 0;
  uint64_t eta_sec = 0;
  uint64_t elapsed_sec = 0;
  uint64_t completion_id = 0;
};

struct FsTaskHooks {
  std::function<bool(const FsTaskItem &item, int &out_files, std::string &err,
                     bool track_task)>
      unzip;
  std::function<bool(const FsTaskItem &item, std::string &err, bool track_task)>
      zip;
  std::function<bool(const std::string &url, const std::string &dest_path,
                     std::string &err, bool track_task)>
      url_dl;
  std::function<void(const std::string &pkg_path)> install_pkg;
  std::function<void()> on_complete;
};

class FsTaskQueue {
public:
  explicit FsTaskQueue(FsTaskHooks hooks = {});
  ~FsTaskQueue();

  bool start(FsTaskOp op, bool overwrite,
             std::vector<FsTaskItem> items, bool auto_install, int &http_status,
             std::string &err_out);

  void cancel();
  bool is_cancelled() const;
  void set_current_file(const std::string &name);
  void add_progress(uint64_t bytes, uint64_t files);
  void set_totals(uint64_t bytes, uint64_t files);
  FsTaskSnapshot snapshot() const;

  bool copy_file(const std::string &src, const std::string &dst,
                 bool overwrite = true, bool track_task = false);
  bool copy_recursive(const std::string &src, const std::string &dst,
                      bool overwrite = true, bool track_task = false);
  bool remove_recursive(const std::string &path, bool track_task = false);

  static void scan_size_recursive(const std::string &path, uint64_t &bytes,
                                  uint64_t &files);
  static bool path_exists(const std::string &path);
  static bool is_same_or_subpath(const std::string &a, const std::string &b);
  static uint64_t mono_ns();
  static bool write_all_fd(int fd, const void *buf, size_t len);

private:
  static void *worker_trampoline(void *arg);
  void worker_run();

  FsTaskHooks hooks_;
  mutable pthread_mutex_t mu_ = PTHREAD_MUTEX_INITIALIZER;
  bool active_ = false;
  std::atomic<bool> cancel_{false};
  FsTaskOp op_ = FsTaskOp::None;
  bool overwrite_ = false;
  bool auto_install_ = false;
  std::vector<FsTaskItem> items_;
  uint64_t total_bytes_ = 0;
  uint64_t done_bytes_ = 0;
  uint64_t total_files_ = 0;
  uint64_t done_files_ = 0;
  std::string current_file_;
  std::string error_;
  bool ok_ = true;
  uint64_t start_ns_ = 0;
  uint64_t finish_ns_ = 0;
  uint64_t completion_id_ = 0;
  struct SpeedSample {
    uint64_t ns = 0;
    uint64_t bytes = 0;
  };
  std::vector<SpeedSample> samples_;
};

} // namespace max::daemon::http
