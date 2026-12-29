#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::netmount {

struct NetShare {
  std::string name;
  std::string url; // http://192.168.1.10:8080/games or smb://192.168.1.10/games
  std::string kind; // "http" or "smb"
};

struct RemoteGameEntry {
  std::string tid;
  std::string name;
  std::string url;
  bool mounted = false;
  bool cached = false;
};

struct ActiveMount {
  std::string tid;
  std::string source_url;
  std::string local_path;
  std::string mount_point;
  uint64_t mounted_at = 0;
  bool active = false;
};

void init();
void shutdown_unmount_all();

std::vector<NetShare> list_shares();
bool add_share(const std::string &name, const std::string &url,
               std::string &err_out);
bool remove_share(const std::string &name);

bool browse_share(const std::string &share_name,
                  std::vector<RemoteGameEntry> &out, std::string &err_out);

bool mount_game(const std::string &share_name, const std::string &tid,
                const std::string &local_override, std::string &err_out);
bool unmount_game(const std::string &tid, std::string &err_out);
std::vector<ActiveMount> list_mounts();

} // namespace max::daemon::netmount
