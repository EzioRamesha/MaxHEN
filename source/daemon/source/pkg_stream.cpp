#include "pkg_stream.hpp"

#include "http_codec.hpp"

#include <cctype>
#include <chrono>
#include <cstdlib>
#include <sys/stat.h>

namespace max::daemon::http {

PkgStreamManager::PkgStreamManager(std::vector<std::string> app_roots)
    : app_roots_(std::move(app_roots)) {}

bool PkgStreamManager::is_base_game_installed(
    std::string_view clean_name, std::string &installed_tid_out) const {
  installed_tid_out.clear();
  std::string upper(clean_name);
  for (char &c : upper)
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
  if (upper.find("PATCH") != std::string::npos ||
      upper.find("UPDATE") != std::string::npos ||
      upper.find("DLC") != std::string::npos) {
    return false;
  }
  std::string tid;
  for (const char *pfx : {"PPSA", "CUSA"}) {
    const size_t p = upper.find(pfx);
    if (p != std::string::npos && p + 9 <= upper.size()) {
      const std::string cand = upper.substr(p, 9);
      if (is_valid_tid(cand)) {
        tid = cand;
        break;
      }
    }
  }
  if (tid.empty())
    return false;
  for (const auto &base : app_roots_) {
    struct stat ast {};
    if (::stat((base + tid).c_str(), &ast) == 0 && S_ISDIR(ast.st_mode)) {
      installed_tid_out = tid;
      return true;
    }
  }
  return false;
}

std::shared_ptr<PkgStreamSession>
PkgStreamManager::create_session(const std::string &clean_name, uint64_t size) {
  auto sess = std::make_shared<PkgStreamSession>();
  const std::time_t now = std::time(nullptr);
  sess->id = "s" +
             std::to_string(seq_.fetch_add(1, std::memory_order_relaxed)) +
             "_" + std::to_string(static_cast<long long>(now));
  sess->name = clean_name;
  sess->size = size;
  sess->last_activity = now;

  std::lock_guard<std::mutex> lk(mu_);
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (!it->second->active || (now - it->second->last_activity) > 1800)
      it = sessions_.erase(it);
    else
      ++it;
  }
  sessions_[sess->id] = sess;
  return sess;
}

std::shared_ptr<PkgStreamSession>
PkgStreamManager::find_session(const std::string &id) {
  std::lock_guard<std::mutex> lk(mu_);
  auto it = sessions_.find(id);
  return (it == sessions_.end()) ? nullptr : it->second;
}

PkgStreamManager::PollResult
PkgStreamManager::poll_next(const std::string &id, int timeout_ms,
                            std::shared_ptr<PkgStreamReq> &req_out) {
  req_out.reset();
  auto sess = find_session(id);
  if (!sess)
    return PollResult::NotFound;

  std::unique_lock<std::mutex> lk(sess->mu);
  sess->last_activity = std::time(nullptr);
  sess->cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
    return !sess->active || !sess->pending_q.empty();
  });
  if (!sess->active)
    return PollResult::Stopped;
  if (sess->pending_q.empty())
    return PollResult::Idle;

  const uint64_t rid = sess->pending_q.front();
  sess->pending_q.pop_front();
  auto it = sess->reqs.find(rid);
  if (it == sess->reqs.end())
    return PollResult::Idle;
  req_out = it->second;
  return PollResult::Ready;
}

bool PkgStreamManager::supply_data(const std::string &id, uint64_t req_id,
                                   const std::string &data) {
  auto sess = find_session(id);
  if (!sess)
    return false;
  std::lock_guard<std::mutex> lk(sess->mu);
  sess->last_activity = std::time(nullptr);
  auto it = sess->reqs.find(req_id);
  if (it != sess->reqs.end()) {
    it->second->data = data;
    it->second->done = true;
    sess->cv.notify_all();
  }
  return true;
}

void PkgStreamManager::stop_session(const std::string &id) {
  auto sess = find_session(id);
  if (!sess)
    return;
  std::lock_guard<std::mutex> lk(sess->mu);
  sess->active = false;
  sess->cv.notify_all();
}

bool PkgStreamManager::request_chunk(
    const std::shared_ptr<PkgStreamSession> &sess, uint64_t offset,
    uint64_t length, int timeout_sec, std::string &data_out) {
  data_out.clear();
  if (!sess)
    return false;

  auto req_obj = std::make_shared<PkgStreamReq>();
  {
    std::lock_guard<std::mutex> lk(sess->mu);
    if (!sess->active)
      return false;
    req_obj->id = sess->next_req_id++;
    req_obj->offset = offset;
    req_obj->length = length;
    sess->reqs[req_obj->id] = req_obj;
    sess->pending_q.push_back(req_obj->id);
    sess->last_activity = std::time(nullptr);
    sess->cv.notify_all();
  }

  bool ok = false;
  {
    std::unique_lock<std::mutex> lk(sess->mu);
    ok = sess->cv.wait_for(lk, std::chrono::seconds(timeout_sec), [&]() {
      return !sess->active || req_obj->done;
    });
    sess->reqs.erase(req_obj->id);
    if (!sess->active || !req_obj->done || req_obj->data.size() != length)
      ok = false;
  }
  if (!ok)
    return false;
  data_out = std::move(req_obj->data);
  return true;
}

ByteRange PkgStreamManager::parse_byte_range(std::string_view headers,
                                             uint64_t total_size) {
  ByteRange r{};
  r.start = 0;
  r.end = total_size > 0 ? (total_size - 1) : 0;
  r.has_range = false;

  size_t rp = headers.find("\r\nRange:");
  if (rp == std::string_view::npos)
    rp = headers.find("\r\nrange:");
  if (rp != std::string_view::npos) {
    size_t vs = rp + 8;
    while (vs < headers.size() && headers[vs] == ' ')
      ++vs;
    const size_t ve = headers.find("\r\n", vs);
    const std::string rstr(ve == std::string_view::npos
                               ? headers.substr(vs)
                               : headers.substr(vs, ve - vs));
    if (rstr.rfind("bytes=", 0) == 0) {
      const std::string spec = rstr.substr(6);
      const size_t dash = spec.find('-');
      if (dash != std::string::npos) {
        r.has_range = true;
        if (dash > 0)
          r.start = std::strtoull(spec.substr(0, dash).c_str(), nullptr, 10);
        if (dash + 1 < spec.size()) {
          const uint64_t req_end =
              std::strtoull(spec.substr(dash + 1).c_str(), nullptr, 10);
          if (req_end < r.end)
            r.end = req_end;
        }
      }
    }
  }
  r.valid = (total_size > 0 && r.start < total_size && r.end >= r.start);
  return r;
}

} // namespace max::daemon::http
