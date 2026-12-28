#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <pthread.h>
#include <string>
#include <vector>

namespace max::daemon::http {

enum class DlStatus : uint8_t {
  Queued = 0,
  Downloading = 1,
  Installing = 2,
  Done = 3,
  Error = 4,
  Cancelled = 5,
  Paused = 6,
};

const char *dl_status_name(DlStatus st);

struct DlQueueItem {
  uint64_t id = 0;
  std::string url;
  std::string name;
  std::string dest;
  DlStatus status = DlStatus::Queued;
  std::string error;
  bool auto_install = true;
  bool delete_after = false;
  bool cancel_requested = false;
  bool pause_requested = false;
  bool remove_on_cancel = false;
  uint8_t connections = 8;
  uint64_t bytes_done = 0;
  uint64_t total_bytes = 0;
  uint64_t speed_bps = 0;
};

struct DlQueueHooks {
  std::string stage_dir = "/data/pkg";
  std::string state_path;
  std::function<bool(const std::string &url, const std::string &dest,
                     std::string &err_out)>
      download;
  std::function<bool(
      const std::string &url, const std::string &part_path,
      const std::function<bool()> &should_stop,
      const std::function<void(uint64_t, uint64_t)> &on_progress,
      std::string &err_out)>
      download_ex;
  std::function<bool(const std::string &dest)> install_pkg;
  std::function<bool(const std::string &dest, bool delete_after)> install_pkg_ex;
  std::function<void()> on_idle;
};

class DlQueue {
public:
  explicit DlQueue(DlQueueHooks hooks);
  ~DlQueue();

  uint64_t enqueue(const std::string &url, const std::string &name,
                   const std::string &dest, bool auto_install,
                   bool delete_after, uint8_t connections = 8);
  bool pause(uint64_t id);
  bool resume(uint64_t id);
  void pause_all();
  void resume_all();
  bool cancel(uint64_t id);
  bool remove(uint64_t id);
  void clear_finished();
  void set_speed_limit_kbps(uint32_t kbps);
  uint32_t speed_limit_kbps() const;
  std::vector<DlQueueItem> list() const;

  // Synchronous single-item step (used by worker thread and host tests).
  bool process_next_sync();

private:
  template <typename Fn> bool update_item(uint64_t id, Fn &&fn);
  void save_state_locked() const;
  void load_state_locked();
  void ensure_worker_locked();
  static void *worker_trampoline(void *arg);
  void worker_loop();

  DlQueueHooks hooks_;
  mutable std::mutex mu_;
  std::vector<DlQueueItem> items_;
  uint64_t next_id_ = 1;
  std::atomic<uint32_t> speed_limit_kbps_{0};
  bool worker_running_ = false;
  bool worker_joinable_ = false;
  bool stop_requested_ = false;
  pthread_t worker_thread_{};
};

} // namespace max::daemon::http
