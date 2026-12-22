#pragma once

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
};

struct DlQueueHooks {
  std::string stage_dir = "/data/pkg";
  std::function<bool(const std::string &url, const std::string &dest,
                     std::string &err_out)>
      download;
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
                   bool delete_after);
  bool cancel(uint64_t id);
  bool remove(uint64_t id);
  void clear_finished();
  std::vector<DlQueueItem> list() const;

  // Synchronous single-item step (used by worker thread and host tests).
  bool process_next_sync();

private:
  template <typename Fn> bool update_item(uint64_t id, Fn &&fn);
  void ensure_worker_locked();
  static void *worker_trampoline(void *arg);
  void worker_loop();

  DlQueueHooks hooks_;
  mutable std::mutex mu_;
  std::vector<DlQueueItem> items_;
  uint64_t next_id_ = 1;
  bool worker_running_ = false;
  bool worker_joinable_ = false;
  bool stop_requested_ = false;
  pthread_t worker_thread_{};
};

} // namespace max::daemon::http
