#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::ntfs_mgr {

struct NtfsVolumeInfo {
  std::string id;      // "ntfs0", "ntfs1", ...
  std::string label;
  std::string device;
  uint64_t total_bytes = 0;
  uint64_t free_bytes = 0;
  bool writable = false;
};

struct NtfsEntry {
  std::string name;
  bool is_dir = false;
  uint64_t size = 0;
  int64_t mtime = 0;
};

int rescan(bool force = false);
std::vector<NtfsVolumeInfo> list_volumes();

bool list_dir(const std::string &vol_id, const std::string &sub_path,
              std::vector<NtfsEntry> &out, std::string &err);
bool stream_to_http_fd(int sock_fd, const std::string &vol_id,
                       const std::string &sub_path, bool as_download,
                       const std::string &range_hdr);

bool copy_to_local(const std::string &vol_id, const std::string &ntfs_path,
                   const std::string &local_dest, bool is_dir,
                   std::string &err);
bool copy_from_local(const std::string &local_src, const std::string &vol_id,
                     const std::string &ntfs_dest_dir, bool is_dir,
                     std::string &err);

bool make_dir(const std::string &vol_id, const std::string &ntfs_path,
              std::string &err);
bool remove_path(const std::string &vol_id, const std::string &ntfs_path,
                 std::string &err);
bool enable_write(const std::string &vol_id, std::string &err);
bool eject_volume(const std::string &vol_id);
/** Flush and cleanly unmount all open NTFS volumes (shutdown, Rest Mode, emergency poweroff). */
void unmount_all();

} // namespace max::daemon::ntfs_mgr
