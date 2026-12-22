#include "fs_task_queue.hpp"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace max::daemon::http {
namespace {

constexpr size_t kCopyBufBytes = 4u * 1024u * 1024u;

struct PipeRing {
  static constexpr int kSlots = 4;
  int in_fd = -1;
  bool track_task = false;
  const FsTaskQueue *owner = nullptr;
  std::vector<std::vector<char>> bufs;
  size_t len[kSlots] = {};
  int head = 0;
  int tail = 0;
  int count = 0;
  bool eof = false;
  bool read_err = false;
  pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t not_full = PTHREAD_COND_INITIALIZER;
  pthread_cond_t not_empty = PTHREAD_COND_INITIALIZER;
};

void *copy_reader_thread(void *arg) {
  auto *r = static_cast<PipeRing *>(arg);
#if defined(POSIX_FADV_DONTNEED)
  off_t read_off = 0;
#endif
  for (;;) {
    pthread_mutex_lock(&r->mu);
    while (r->count == PipeRing::kSlots && !r->read_err &&
           !(r->track_task && r->owner && r->owner->is_cancelled())) {
      pthread_cond_wait(&r->not_full, &r->mu);
    }
    if (r->read_err ||
        (r->track_task && r->owner && r->owner->is_cancelled())) {
      r->eof = true;
      pthread_cond_signal(&r->not_empty);
      pthread_mutex_unlock(&r->mu);
      break;
    }
    const int slot = r->head;
    pthread_mutex_unlock(&r->mu);

    char *dst_buf = r->bufs[static_cast<size_t>(slot)].data();
    size_t got = 0;
    bool hit_eof = false;
    bool err = false;
    while (got < kCopyBufBytes) {
      if (r->track_task && r->owner && r->owner->is_cancelled()) {
        err = true;
        break;
      }
      const ssize_t n = ::read(r->in_fd, dst_buf + got, kCopyBufBytes - got);
      if (n == 0) {
        hit_eof = true;
        break;
      }
      if (n < 0) {
        if (errno == EINTR)
          continue;
        err = true;
        break;
      }
      got += static_cast<size_t>(n);
    }
    if (got > 0) {
#if defined(POSIX_FADV_DONTNEED)
      (void)posix_fadvise(r->in_fd, read_off, static_cast<off_t>(got),
                          POSIX_FADV_DONTNEED);
      read_off += static_cast<off_t>(got);
#endif
    }

    pthread_mutex_lock(&r->mu);
    if (got > 0) {
      r->len[slot] = got;
      r->head = (r->head + 1) % PipeRing::kSlots;
      r->count++;
    }
    if (err)
      r->read_err = true;
    if (hit_eof || err)
      r->eof = true;
    pthread_cond_signal(&r->not_empty);
    pthread_mutex_unlock(&r->mu);
    if (hit_eof || err)
      break;
  }
  return nullptr;
}

} // namespace

bool parse_fs_task_op(std::string_view s, FsTaskOp &out) {
  if (s == "copy") { out = FsTaskOp::Copy; return true; }
  if (s == "move") { out = FsTaskOp::Move; return true; }
  if (s == "delete") { out = FsTaskOp::Delete; return true; }
  if (s == "zip") { out = FsTaskOp::Zip; return true; }
  if (s == "unzip") { out = FsTaskOp::Unzip; return true; }
  if (s == "url_dl") { out = FsTaskOp::UrlDl; return true; }
  if (s == "custom") { out = FsTaskOp::Custom; return true; }
  return false;
}

const char *fs_task_op_name(FsTaskOp op) {
  switch (op) {
  case FsTaskOp::None: return "";
  case FsTaskOp::Copy: return "copy";
  case FsTaskOp::Move: return "move";
  case FsTaskOp::Delete: return "delete";
  case FsTaskOp::Zip: return "zip";
  case FsTaskOp::Unzip: return "unzip";
  case FsTaskOp::UrlDl: return "url_dl";
  case FsTaskOp::Custom: return "custom";
  }
  return "";
}

FsTaskQueue::FsTaskQueue(FsTaskHooks hooks) : hooks_(std::move(hooks)) {}

FsTaskQueue::~FsTaskQueue() { pthread_mutex_destroy(&mu_); }

uint64_t FsTaskQueue::mono_ns() {
  struct timespec ts {};
  if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
         static_cast<uint64_t>(ts.tv_nsec);
}

bool FsTaskQueue::path_exists(const std::string &path) {
  struct stat st {};
  return ::lstat(path.c_str(), &st) == 0;
}

bool FsTaskQueue::is_same_or_subpath(const std::string &a,
                                     const std::string &b) {
  if (a == b)
    return true;
  if (b.size() > a.size() && b.compare(0, a.size(), a) == 0 &&
      (a == "/" || b[a.size()] == '/')) {
    return true;
  }
  return false;
}

bool FsTaskQueue::write_all_fd(int fd, const void *buf, size_t len) {
  const auto *p = static_cast<const unsigned char *>(buf);
  size_t off = 0;
  while (off < len) {
    const ssize_t n = ::write(fd, p + off, len - off);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (n == 0)
      return false;
    off += static_cast<size_t>(n);
  }
  return true;
}

void FsTaskQueue::scan_size_recursive(const std::string &path, uint64_t &bytes,
                                      uint64_t &files) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0)
    return;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(path.c_str());
    if (!d)
      return;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (std::strcmp(de->d_name, ".") == 0 ||
          std::strcmp(de->d_name, "..") == 0)
        continue;
      scan_size_recursive((path == "/" ? "/" : path + "/") + de->d_name, bytes,
                          files);
    }
    ::closedir(d);
    return;
  }
  bytes += static_cast<uint64_t>(st.st_size);
  files += 1;
}

bool FsTaskQueue::start(FsTaskOp op, bool overwrite,
                        std::vector<FsTaskItem> items, bool auto_install,
                        int &http_status, std::string &err_out) {
  pthread_mutex_lock(&mu_);
  if (active_) {
    pthread_mutex_unlock(&mu_);
    http_status = 409;
    err_out = "Another transfer is already running";
    return false;
  }
  active_ = true;
  cancel_.store(false, std::memory_order_release);
  op_ = op;
  overwrite_ = overwrite;
  auto_install_ = auto_install;
  items_ = std::move(items);
  total_bytes_ = 0;
  done_bytes_ = 0;
  total_files_ = 0;
  done_files_ = 0;
  current_file_.clear();
  error_.clear();
  ok_ = true;
  start_ns_ = mono_ns();
  finish_ns_ = 0;
  samples_.clear();
  samples_.push_back({start_ns_, 0});
  pthread_mutex_unlock(&mu_);

  pthread_t wt{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
  const int rc = pthread_create(&wt, &attr, worker_trampoline, this);
  pthread_attr_destroy(&attr);
  if (rc != 0) {
    pthread_mutex_lock(&mu_);
    active_ = false;
    pthread_mutex_unlock(&mu_);
    http_status = 500;
    err_out = "Failed to start worker";
    return false;
  }
  pthread_detach(wt);
  return true;
}

void FsTaskQueue::cancel() { cancel_.store(true, std::memory_order_release); }

bool FsTaskQueue::is_cancelled() const {
  return cancel_.load(std::memory_order_acquire);
}

void FsTaskQueue::set_current_file(const std::string &name) {
  pthread_mutex_lock(&mu_);
  current_file_ = name;
  pthread_mutex_unlock(&mu_);
}

void FsTaskQueue::add_progress(uint64_t bytes, uint64_t files) {
  pthread_mutex_lock(&mu_);
  done_bytes_ += bytes;
  done_files_ += files;
  const uint64_t now = mono_ns();
  if (samples_.empty() || now - samples_.back().ns >= 250000000ULL) {
    samples_.push_back({now, done_bytes_});
    while (samples_.size() > 120 ||
           (samples_.size() > 2 &&
            now - samples_.front().ns > 30000000000ULL)) {
      samples_.erase(samples_.begin());
    }
  }
  pthread_mutex_unlock(&mu_);
}

void FsTaskQueue::set_totals(uint64_t bytes, uint64_t files) {
  pthread_mutex_lock(&mu_);
  total_bytes_ = bytes;
  total_files_ = files;
  pthread_mutex_unlock(&mu_);
}

FsTaskSnapshot FsTaskQueue::snapshot() const {
  FsTaskSnapshot snap;
  pthread_mutex_lock(&mu_);
  const uint64_t now = mono_ns();
  const bool expired =
      (!active_ && finish_ns_ > 0 && now - finish_ns_ > 300000000000ULL);
  snap.active = active_;
  snap.op = expired ? FsTaskOp::None : op_;
  snap.total_bytes = expired ? 0 : total_bytes_;
  snap.done_bytes = expired ? 0 : done_bytes_;
  snap.total_files = expired ? 0 : total_files_;
  snap.done_files = expired ? 0 : done_files_;
  snap.current_file = expired ? std::string() : current_file_;
  snap.error = expired ? std::string() : error_;
  snap.ok = expired ? true : ok_;
  snap.start_ns = start_ns_;
  snap.completion_id = completion_id_;
  if (active_ && start_ns_ > 0 && now > start_ns_) {
    snap.elapsed_sec = (now - start_ns_) / 1000000000ULL;
    if (samples_.size() >= 2) {
      const uint64_t dt_ns = now - samples_.front().ns;
      const uint64_t db = (done_bytes_ >= samples_.front().bytes)
                              ? (done_bytes_ - samples_.front().bytes)
                              : 0;
      if (dt_ns >= 250000000ULL && db > 0) {
        snap.speed_bps = (db * 1000000000ULL) / dt_ns;
        if (snap.speed_bps > 0 && total_bytes_ > done_bytes_)
          snap.eta_sec = (total_bytes_ - done_bytes_) / snap.speed_bps;
      }
    }
  } else if (!expired && finish_ns_ > start_ns_ && start_ns_ > 0) {
    snap.elapsed_sec = (finish_ns_ - start_ns_) / 1000000000ULL;
  }
  pthread_mutex_unlock(&mu_);
  return snap;
}

bool FsTaskQueue::copy_file(const std::string &src, const std::string &dst,
                            bool overwrite, bool track_task) {
  if (!overwrite && path_exists(dst))
    return false;
  const int in_fd = ::open(src.c_str(), O_RDONLY);
  if (in_fd < 0)
    return false;
  struct stat src_st {};
  const off_t src_size = (::fstat(in_fd, &src_st) == 0) ? src_st.st_size : 0;
#if defined(POSIX_FADV_SEQUENTIAL)
  (void)posix_fadvise(in_fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif

  static std::atomic<uint32_t> s_copy_seq{0};
  const std::string tmp_dst =
      dst + ".maxtmp." + std::to_string(static_cast<long>(::getpid())) + "." +
      std::to_string(s_copy_seq.fetch_add(1, std::memory_order_relaxed));
  const int out_fd = ::open(tmp_dst.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
  if (out_fd < 0) {
    ::close(in_fd);
    return false;
  }
#if !defined(__APPLE__)
  if (src_size > 0)
    (void)posix_fallocate(out_fd, 0, src_size);
#endif

  if (track_task) {
    const size_t sl = src.find_last_of('/');
    set_current_file(sl == std::string::npos ? src : src.substr(sl + 1));
  }

  bool ok = true;
  if (src_size < static_cast<off_t>(kCopyBufBytes)) {
    std::vector<char> buf(
        src_size > 0 ? static_cast<size_t>(src_size) : 65536u);
    for (;;) {
      if (track_task && is_cancelled()) {
        ok = false;
        break;
      }
      const ssize_t n = ::read(in_fd, buf.data(), buf.size());
      if (n == 0)
        break;
      if (n < 0) {
        if (errno == EINTR)
          continue;
        ok = false;
        break;
      }
      if (!write_all_fd(out_fd, buf.data(), static_cast<size_t>(n))) {
        ok = false;
        break;
      }
      if (track_task)
        add_progress(static_cast<uint64_t>(n), 0);
    }
  } else {
    constexpr off_t kSyncWindowBytes = 256 * 1024 * 1024;
    PipeRing ring;
    ring.in_fd = in_fd;
    ring.track_task = track_task;
    ring.owner = this;
    ring.bufs.resize(PipeRing::kSlots);
    for (int i = 0; i < PipeRing::kSlots; ++i)
      ring.bufs[static_cast<size_t>(i)].resize(kCopyBufBytes);

    pthread_t rt{};
    if (pthread_create(&rt, nullptr, copy_reader_thread, &ring) != 0) {
      ::close(out_fd);
      ::close(in_fd);
      (void)::unlink(tmp_dst.c_str());
      return false;
    }

#if defined(POSIX_FADV_DONTNEED)
    off_t sync_off = 0;
#endif
    off_t since_sync = 0;
    for (;;) {
      pthread_mutex_lock(&ring.mu);
      while (ring.count == 0 && !ring.eof)
        pthread_cond_wait(&ring.not_empty, &ring.mu);
      if (ring.count == 0 && ring.eof) {
        if (ring.read_err)
          ok = false;
        pthread_mutex_unlock(&ring.mu);
        break;
      }
      const int slot = ring.tail;
      const size_t n = ring.len[slot];
      pthread_mutex_unlock(&ring.mu);

      if (track_task && is_cancelled()) {
        ok = false;
        pthread_mutex_lock(&ring.mu);
        ring.read_err = true;
        pthread_cond_signal(&ring.not_full);
        pthread_mutex_unlock(&ring.mu);
        break;
      }

      if (!write_all_fd(out_fd, ring.bufs[static_cast<size_t>(slot)].data(),
                        n)) {
        ok = false;
        pthread_mutex_lock(&ring.mu);
        ring.read_err = true;
        pthread_cond_signal(&ring.not_full);
        pthread_mutex_unlock(&ring.mu);
        break;
      }

      pthread_mutex_lock(&ring.mu);
      ring.tail = (ring.tail + 1) % PipeRing::kSlots;
      ring.count--;
      pthread_cond_signal(&ring.not_full);
      pthread_mutex_unlock(&ring.mu);

      if (track_task)
        add_progress(static_cast<uint64_t>(n), 0);

      since_sync += static_cast<off_t>(n);
      if (since_sync >= kSyncWindowBytes) {
#if defined(POSIX_FADV_DONTNEED)
        (void)posix_fadvise(out_fd, sync_off, since_sync, POSIX_FADV_DONTNEED);
        sync_off += since_sync;
#endif
        since_sync = 0;
      }
    }
    pthread_join(rt, nullptr);
    if (ok && since_sync > 0) {
#if defined(__ORBIS__) || defined(PS4) || defined(__APPLE__)
      (void)::fsync(out_fd);
#else
      (void)::fdatasync(out_fd);
#endif
#if defined(POSIX_FADV_DONTNEED)
      (void)posix_fadvise(out_fd, sync_off, since_sync, POSIX_FADV_DONTNEED);
#endif
    }
  }

  if (ok && src_size < static_cast<off_t>(kCopyBufBytes)) {
    if (::fsync(out_fd) != 0)
      ok = false;
  }
  if (::close(out_fd) != 0)
    ok = false;
  ::close(in_fd);
  if (ok && ::rename(tmp_dst.c_str(), dst.c_str()) != 0)
    ok = false;
  if (!ok) {
    (void)::unlink(tmp_dst.c_str());
  } else if (track_task) {
    add_progress(0, 1);
  }
  return ok;
}

bool FsTaskQueue::copy_recursive(const std::string &src, const std::string &dst,
                                 bool overwrite, bool track_task) {
  if (is_same_or_subpath(src, dst))
    return false;
  struct stat st {};
  if (::lstat(src.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    (void)::mkdir(dst.c_str(), 0777);
    DIR *d = ::opendir(src.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (track_task && is_cancelled()) {
        ok = false;
        break;
      }
      if (std::strcmp(de->d_name, ".") == 0 ||
          std::strcmp(de->d_name, "..") == 0)
        continue;
      const std::string sp = (src == "/" ? "/" : src + "/") + de->d_name;
      const std::string dp = (dst == "/" ? "/" : dst + "/") + de->d_name;
      if (!copy_recursive(sp, dp, overwrite, track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok;
  }
  return copy_file(src, dst, overwrite, track_task);
}

bool FsTaskQueue::remove_recursive(const std::string &path, bool track_task) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0)
    return false;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = ::opendir(path.c_str());
    if (!d)
      return false;
    bool ok = true;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (track_task && is_cancelled()) {
        ok = false;
        break;
      }
      if (std::strcmp(de->d_name, ".") == 0 ||
          std::strcmp(de->d_name, "..") == 0)
        continue;
      if (!remove_recursive((path == "/" ? "/" : path + "/") + de->d_name,
                            track_task)) {
        ok = false;
        break;
      }
    }
    ::closedir(d);
    return ok && (::rmdir(path.c_str()) == 0);
  }
  if (track_task) {
    const size_t sl = path.find_last_of('/');
    set_current_file(sl == std::string::npos ? path : path.substr(sl + 1));
  }
  const bool ok = (::unlink(path.c_str()) == 0);
  if (ok && track_task)
    add_progress(static_cast<uint64_t>(st.st_size), 1);
  return ok;
}

void *FsTaskQueue::worker_trampoline(void *arg) {
  static_cast<FsTaskQueue *>(arg)->worker_run();
  return nullptr;
}

void FsTaskQueue::worker_run() {
  pthread_mutex_lock(&mu_);
  const FsTaskOp op = op_;
  const bool overwrite = overwrite_;
  const bool auto_install = auto_install_;
  const std::vector<FsTaskItem> items = items_;
  pthread_mutex_unlock(&mu_);

  uint64_t tot_b = 0, tot_f = 0;
  if (op == FsTaskOp::Copy || op == FsTaskOp::Move || op == FsTaskOp::Delete ||
      op == FsTaskOp::Zip) {
    for (const auto &it : items)
      scan_size_recursive(it.from, tot_b, tot_f);
  }

  pthread_mutex_lock(&mu_);
  total_bytes_ = tot_b;
  total_files_ = tot_f;
  start_ns_ = mono_ns();
  pthread_mutex_unlock(&mu_);

  bool ok = true;
  std::string err;
  for (const auto &it : items) {
    if (is_cancelled()) {
      ok = false;
      err = "Cancelled";
      break;
    }
    switch (op) {
    case FsTaskOp::None:
      break;
    case FsTaskOp::Delete:
      if (!remove_recursive(it.from, true)) {
        ok = false;
        err = "Delete failed: " + it.from;
      }
      break;
    case FsTaskOp::Copy:
      if (!copy_recursive(it.from, it.to, overwrite, true)) {
        ok = false;
        err = is_cancelled() ? "Cancelled" : ("Copy failed: " + it.from);
      }
      break;
    case FsTaskOp::Move: {
      if (!overwrite && path_exists(it.to)) {
        ok = false;
        err = "Destination exists: " + it.to;
        break;
      }
      if (it.from == it.to)
        break;
      std::string bak;
      if (overwrite && path_exists(it.to)) {
        bak = it.to + ".maxbak";
        (void)remove_recursive(bak, false);
        if (::rename(it.to.c_str(), bak.c_str()) != 0) {
          ok = false;
          err = "Failed to stage existing destination: " + it.to;
          break;
        }
      }
      bool moved = false;
      if (::rename(it.from.c_str(), it.to.c_str()) == 0) {
        uint64_t b = 0, f = 0;
        scan_size_recursive(it.to, b, f);
        add_progress(b, f);
        moved = true;
      } else if (errno == EXDEV) {
        if (copy_recursive(it.from, it.to, overwrite, true) &&
            remove_recursive(it.from, false)) {
          moved = true;
        }
      }
      if (moved) {
        if (!bak.empty())
          (void)remove_recursive(bak, false);
      } else {
        if (!bak.empty()) {
          (void)remove_recursive(it.to, false);
          (void)::rename(bak.c_str(), it.to.c_str());
        }
        ok = false;
        err = is_cancelled() ? "Cancelled" : ("Move failed: " + it.from);
      }
      break;
    }
    case FsTaskOp::Unzip: {
      int cnt = 0;
      const bool uok = hooks_.unzip && hooks_.unzip(it, cnt, err, true);
      if (!uok) {
        ok = false;
        if (err.empty())
          err = "Extract failed";
      }
      break;
    }
    case FsTaskOp::Zip: {
      const bool zok = hooks_.zip && hooks_.zip(it, err, true);
      if (!zok) {
        ok = false;
        if (err.empty())
          err = "Compress failed";
      }
      break;
    }
    case FsTaskOp::UrlDl:
      set_current_file(it.to);
      if (!hooks_.url_dl || !hooks_.url_dl(it.from, it.to, err, true)) {
        ok = false;
        if (err.empty())
          err = "Download failed";
        break;
      }
      add_progress(0, 1);
      if (auto_install && hooks_.install_pkg)
        hooks_.install_pkg(it.to);
      break;
    case FsTaskOp::Custom:
      if (!it.custom_fn || !it.custom_fn(err)) {
        ok = false;
        if (err.empty())
          err = "Task failed";
      }
      break;
    }
    if (!ok)
      break;
  }

  pthread_mutex_lock(&mu_);
  ok_ = ok;
  error_ = err;
  active_ = false;
  finish_ns_ = mono_ns();
  ++completion_id_;
  pthread_mutex_unlock(&mu_);
  if (hooks_.on_complete)
    hooks_.on_complete();
}

} // namespace max::daemon::http
