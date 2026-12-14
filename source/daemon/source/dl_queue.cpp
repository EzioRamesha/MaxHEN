#include "dl_queue.hpp"

#include <algorithm>
#include <pthread.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::http {

DlQueue::DlQueue(DlQueueHooks hooks) : hooks_(std::move(hooks)) {}

uint64_t DlQueue::enqueue(const std::string &url, const std::string &name,
                          const std::string &dest, bool auto_install,
                          bool delete_after) {
  std::lock_guard<std::mutex> lock(mu_);
  DlQueueItem item;
  item.id = next_id_++;
  item.url = url;
  item.name = name;
  item.dest = dest;
  item.status = "queued";
  item.auto_install = auto_install;
  item.delete_after = delete_after;
  const uint64_t id = item.id;
  items_.push_back(std::move(item));
  ensure_worker_locked();
  return id;
}

bool DlQueue::cancel(uint64_t id) {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto &it : items_) {
    if (it.id == id) {
      it.cancelled = true;
      if (it.status == "queued")
        it.status = "cancelled";
      return true;
    }
  }
  return false;
}

bool DlQueue::remove(uint64_t id) {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = items_.begin(); it != items_.end(); ++it) {
    if (it->id == id) {
      if (it->status == "downloading")
        it->cancelled = true;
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
                       return it.status == "done" || it.status == "error" ||
                              it.status == "cancelled";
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
      if (it.status == "queued" && !it.cancelled) {
        it.status = "downloading";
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
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto &it : items_) {
      if (it.id == cur.id) {
        was_cancelled = it.cancelled;
        break;
      }
    }
  }
  if (was_cancelled) {
    (void)::unlink(cur.dest.c_str());
    std::lock_guard<std::mutex> lock(mu_);
    for (auto &it : items_) {
      if (it.id == cur.id) {
        it.status = "cancelled";
        break;
      }
    }
    return true;
  }
  if (!ok) {
    (void)::unlink(cur.dest.c_str());
    std::lock_guard<std::mutex> lock(mu_);
    for (auto &it : items_) {
      if (it.id == cur.id) {
        it.status = "error";
        it.error = err.empty() ? "Download failed" : err;
        break;
      }
    }
    return true;
  }

  bool installed_ok = true;
  if (cur.auto_install && cur.dest.size() >= 4 &&
      strcasecmp(cur.dest.c_str() + cur.dest.size() - 4, ".pkg") == 0) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto &it : items_) {
        if (it.id == cur.id) {
          it.status = "installing";
          break;
        }
      }
    }
    installed_ok = hooks_.install_pkg ? hooks_.install_pkg(cur.dest) : false;
    if (installed_ok && cur.delete_after)
      (void)::unlink(cur.dest.c_str());
  }

  std::lock_guard<std::mutex> lock(mu_);
  for (auto &it : items_) {
    if (it.id == cur.id) {
      it.status = installed_ok ? "done" : "error";
      if (!installed_ok)
        it.error = "ShellUI install failed";
      break;
    }
  }
  return true;
}

void DlQueue::ensure_worker_locked() {
  if (worker_running_)
    return;
  worker_running_ = true;
  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, worker_trampoline, this) != 0)
    worker_running_ = false;
  pthread_attr_destroy(&attr);
}

void *DlQueue::worker_trampoline(void *arg) {
  static_cast<DlQueue *>(arg)->worker_loop();
  return nullptr;
}

void DlQueue::worker_loop() {
  for (;;) {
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
