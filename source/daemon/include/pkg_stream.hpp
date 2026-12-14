#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace max::daemon::http {

struct PkgStreamReq {
  uint64_t id = 0;
  uint64_t offset = 0;
  uint64_t length = 0;
  bool done = false;
  std::string data;
};

struct PkgStreamSession {
  std::string id;
  std::string name;
  uint64_t size = 0;
  bool active = true;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<uint64_t> pending_q;
  std::unordered_map<uint64_t, std::shared_ptr<PkgStreamReq>> reqs;
  uint64_t next_req_id = 1;
  std::time_t last_activity = 0;
};

struct ByteRange {
  uint64_t start = 0;
  uint64_t end = 0;
  bool has_range = false;
  bool valid = false;
};

class PkgStreamManager {
public:
  explicit PkgStreamManager(
      std::vector<std::string> app_roots = {"/user/app/",
                                            "/mnt/ext0/user/app/",
                                            "/mnt/ext1/user/app/"});

  // Returns true if clean_name looks like a base-game PKG whose TitleID
  // directory already exists under app_roots_.
  bool is_base_game_installed(std::string_view clean_name,
                              std::string &installed_tid_out) const;

  std::shared_ptr<PkgStreamSession> create_session(const std::string &clean_name,
                                                   uint64_t size);
  std::shared_ptr<PkgStreamSession> find_session(const std::string &id);

  enum class PollResult { NotFound, Stopped, Idle, Ready };
  PollResult poll_next(const std::string &id, int timeout_ms,
                       std::shared_ptr<PkgStreamReq> &req_out);

  bool supply_data(const std::string &id, uint64_t req_id,
                   const std::string &data);
  void stop_session(const std::string &id);

  bool request_chunk(const std::shared_ptr<PkgStreamSession> &sess,
                     uint64_t offset, uint64_t length, int timeout_sec,
                     std::string &data_out);

  static ByteRange parse_byte_range(std::string_view headers,
                                    uint64_t total_size);

private:
  std::vector<std::string> app_roots_;
  std::mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<PkgStreamSession>> sessions_;
  std::atomic<uint64_t> seq_{1};
};

} // namespace max::daemon::http
