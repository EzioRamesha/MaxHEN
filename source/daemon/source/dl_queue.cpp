#include "dl_queue.hpp"

#include <algorithm>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::http {

const char *dl_status_name(DlStatus st) {
  switch (st) {
  case DlStatus::Queued: return "queued";
  case DlStatus::Downloading: return "downloading";
  case DlStatus::Installing: return "installing";
  case DlStatus::Done: return "done";
  case DlStatus::Error: return "error";
  case DlStatus::Cancelled: return "cancelled";
  }
  return "queued";
}

DlQueue::DlQueue(DlQueueHooks hooks) : hooks_(std::move(hooks)) {}

DlQueue::~DlQueue() {
  pthread_t th{};
  bool should_join = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_requested_ = true;
    if (worker_joinable_) {
      th = worker_thread_;
      worker_joinable_ = false;
      should_join = true;
    }
  }
  if (should_join) {
    (void)pthread_join(th, nullptr);
  }
}

template <typename Fn> bool DlQueue::update_item(uint64_t id, Fn &&fn) {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto &it : items_) {
    if (it.id == id) {
      fn(it);
      return true;
    }
  }
  return false;
}

uint64_t DlQueue::enqueue(const std::string &url, const std::string &name,
                          const std::string &dest, bool auto_install,
                          bool delete_after) {
  std::lock_guard<std::mutex> lock(mu_);
  DlQueueItem item;
  item.id = next_id_++;
  item.url = url;
  item.name = name;
  item.dest = dest;
  item.status = DlStatus::Queued;
  item.auto_install = auto_install;
  item.delete_after = delete_after;
  const uint64_t id = item.id;
  items_.push_back(std::move(item));
  ensure_worker_locked();
  return id;
}

bool DlQueue::cancel(uint64_t id) {
  return update_item(id, [](DlQueueItem &it) {
    it.cancel_requested = true;
    if (it.status == DlStatus::Queued)
      it.status = DlStatus::Cancelled;
  });
}

bool DlQueue::remove(uint64_t id) {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = items_.begin(); it != items_.end(); ++it) {
    if (it->id == id) {
      if (it->status == DlStatus::Downloading)
        it->cancel_requested = true;
      else
        items_.erase(it);
      return true;
    }
  }
  return false;
}

void DlQueue::clear_finished() {
  std::lock_guard<std::mutex> lock(mu_);
  items_.erase(
      std::remove_if(items_.begin(), items_.end(),
                     [](const DlQueueItem &it) {
                       return it.status == DlStatus::Done ||
                              it.status == DlStatus::Error ||
                              it.status == DlStatus::Cancelled;
                     }),
      items_.end());
}

std::vector<DlQueueItem> DlQueue::list() const {
  std::lock_guard<std::mutex> lock(mu_);
  return items_;
}

bool DlQueue::process_next_sync() {
  DlQueueItem cur{};
  {
    std::lock_guard<std::mutex> lock(mu_);
    bool found = false;
    for (auto &it : items_) {
      if (it.status == DlStatus::Queued && !it.cancel_requested) {
        it.status = DlStatus::Downloading;
        cur = it;
        found = true;
        break;
      }
    }
    if (!found)
      return false;
  }

  if (!hooks_.stage_dir.empty())
    (void)::mkdir(hooks_.stage_dir.c_str(), 0777);

  std::string err;
  const bool ok =
      hooks_.download ? hooks_.download(cur.url, cur.dest, err) : false;

  bool was_cancelled = false;
  (void)update_item(cur.id, [&](const DlQueueItem &it) {
    was_cancelled = it.cancel_requested;
  });
  if (was_cancelled) {
    (void)::unlink(cur.dest.c_str());
    (void)update_item(cur.id, [](DlQueueItem &it) {
      it.status = DlStatus::Cancelled;
    });
    return true;
  }
  if (!ok) {
    (void)::unlink(cur.dest.c_str());
    (void)update_item(cur.id, [&](DlQueueItem &it) {
      it.status = DlStatus::Error;
      it.error = err.empty() ? "Download failed" : err;
    });
    return true;
  }

  bool installed_ok = true;
  if (cur.auto_install && cur.dest.size() >= 4 &&
      strcasecmp(cur.dest.c_str() + cur.dest.size() - 4, ".pkg") == 0) {
    (void)update_item(cur.id, [](DlQueueItem &it) {
      it.status = DlStatus::Installing;
    });
    if (hooks_.install_pkg_ex) {
      installed_ok = hooks_.install_pkg_ex(cur.dest, cur.delete_after);
    } else {
      installed_ok = hooks_.install_pkg ? hooks_.install_pkg(cur.dest) : false;
      if (installed_ok && cur.delete_after)
        (void)::unlink(cur.dest.c_str());
    }
  }

  (void)update_item(cur.id, [&](DlQueueItem &it) {
    it.status = installed_ok ? DlStatus::Done : DlStatus::Error;
    if (!installed_ok)
      it.error = "Package install failed";
  });
  return true;
}

void DlQueue::ensure_worker_locked() {
  if (worker_running_ || stop_requested_)
    return;
  if (worker_joinable_) {
    (void)pthread_join(worker_thread_, nullptr);
    worker_joinable_ = false;
  }
  worker_running_ = true;
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  (void)pthread_attr_setstacksize(&attr, 2u * 1024u * 1024u);
  if (pthread_create(&worker_thread_, &attr, worker_trampoline, this) != 0) {
    worker_running_ = false;
  } else {
    worker_joinable_ = true;
  }
  pthread_attr_destroy(&attr);
}

void *DlQueue::worker_trampoline(void *arg) {
  static_cast<DlQueue *>(arg)->worker_loop();
  return nullptr;
}

void DlQueue::worker_loop() {
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (stop_requested_) {
        worker_running_ = false;
        return;
      }
    }
    if (!process_next_sync()) {
      std::lock_guard<std::mutex> lock(mu_);
      worker_running_ = false;
      break;
    }
  }
  if (hooks_.on_idle)
    hooks_.on_idle();
}

} // namespace max::daemon::http
