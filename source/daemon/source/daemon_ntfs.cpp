#include "daemon_ntfs.hpp"

#include <max/log.h>

extern "C" {
#include "bdev.h"
#include "ntfs.h"
#include "part.h"
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace max::daemon::ntfs_mgr {
namespace {

struct MountedVol {
  std::string id;
  std::string device;
  std::string label;
  ntfs_vol_t *vol = nullptr;
  uint64_t total_bytes = 0;
  uint64_t free_bytes = 0;
};

std::mutex g_mu;
std::vector<MountedVol> g_vols;
int g_next_id = 0;

std::string norm_sub(std::string p) {
  if (p.empty())
    return "/";
  if (p[0] != '/')
    p = "/" + p;
  while (p.size() > 1 && p.back() == '/')
    p.pop_back();
  return p;
}

ntfs_vol_t *find_vol_locked(const std::string &vol_id) {
  for (const auto &v : g_vols) {
    if (v.id == vol_id)
      return v.vol;
  }
  return nullptr;
}

void mkdir_p_local(const std::string &dir) {
  std::string cur;
  for (char c : dir) {
    cur.push_back(c);
    if (c == '/' && cur.size() > 1)
      (void)::mkdir(cur.c_str(), 0777);
  }
  if (!cur.empty())
    (void)::mkdir(cur.c_str(), 0777);
}

bool send_all_sock(int fd, const void *buf, size_t len) {
  const char *p = static_cast<const char *>(buf);
  size_t off = 0;
  while (off < len) {
    const ssize_t w = ::send(fd, p + off, len - off, 0);
    if (w <= 0)
      return false;
    off += static_cast<size_t>(w);
  }
  return true;
}

bool write_all_local(int fd, const void *buf, size_t len) {
  const char *p = static_cast<const char *>(buf);
  size_t off = 0;
  while (off < len) {
    const ssize_t w = ::write(fd, p + off, len - off);
    if (w <= 0) {
      if (w < 0 && errno == EINTR)
        continue;
      return false;
    }
    off += static_cast<size_t>(w);
  }
  return true;
}

struct DirCollect {
  std::vector<NtfsEntry> *out = nullptr;
};

int readdir_cb(void *ctx, const char *name, const ntfs_stat_t *st) {
  auto *dc = static_cast<DirCollect *>(ctx);
  if (!name || !st || !dc->out)
    return 0;
  NtfsEntry e{};
  e.name = name;
  e.is_dir = (st->is_dir != 0);
  e.size = st->size;
  e.mtime = st->mtime;
  dc->out->push_back(std::move(e));
  return 0;
}

bool copy_ntfs_to_local_locked(ntfs_vol_t *v, const std::string &ntfs_path,
                               const std::string &local_dest, bool is_dir,
                               std::string &err) {
  const std::string np = norm_sub(ntfs_path);
  uint64_t ino = 0;
  if (ntfs_lookup(v, np.c_str(), &ino) != 0) {
    err = "NTFS path not found: " + np;
    return false;
  }
  ntfs_stat_t st{};
  if (ntfs_stat(v, ino, &st) != 0) {
    err = "ntfs_stat failed";
    return false;
  }
  if (st.is_dir || is_dir) {
    mkdir_p_local(local_dest);
    std::vector<NtfsEntry> ents;
    DirCollect dc{&ents};
    if (ntfs_readdir(v, ino, readdir_cb, &dc) != 0) {
      err = "ntfs_readdir failed";
      return false;
    }
    for (const auto &e : ents) {
      const std::string sub_n = (np == "/" ? "" : np) + "/" + e.name;
      const std::string sub_l = local_dest + "/" + e.name;
      if (!copy_ntfs_to_local_locked(v, sub_n, sub_l, e.is_dir, err))
        return false;
    }
    return true;
  }

  ntfs_file_t *nf = nullptr;
  if (ntfs_open(v, ino, &nf) != 0 || !nf) {
    err = "ntfs_open failed";
    return false;
  }
  const size_t sl = local_dest.find_last_of('/');
  if (sl != std::string::npos && sl > 0)
    mkdir_p_local(local_dest.substr(0, sl));
  const std::string tmp_local = local_dest + ".maxtmp";
  const int wfd = ::open(tmp_local.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (wfd < 0) {
    ntfs_close(nf);
    err = "Failed to open local destination";
    return false;
  }
  std::vector<char> buf(256u * 1024u);
  uint64_t off = 0;
  const uint64_t tot = ntfs_file_size(nf);
  bool ok = true;
  while (off < tot) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), tot - off));
    const ssize_t nr = ntfs_pread(nf, buf.data(), want, off);
    if (nr <= 0) {
      ok = false;
      break;
    }
    if (!write_all_local(wfd, buf.data(), static_cast<size_t>(nr))) {
      ok = false;
      break;
    }
    off += static_cast<uint64_t>(nr);
  }
  if (ok && ::fsync(wfd) != 0)
    ok = false;
  if (::close(wfd) != 0)
    ok = false;
  ntfs_close(nf);
  if (ok && ::rename(tmp_local.c_str(), local_dest.c_str()) != 0)
    ok = false;
  if (!ok) {
    (void)::unlink(tmp_local.c_str());
    err = "Copy from NTFS interrupted";
  }
  return ok;
}

bool ensure_ntfs_dir_locked(ntfs_vol_t *v, const std::string &ntfs_dir,
                            uint64_t &out_ino, std::string &err) {
  const std::string np = norm_sub(ntfs_dir);
  if (np == "/") {
    out_ino = NTFS_ROOT_INODE;
    return true;
  }
  if (ntfs_lookup(v, np.c_str(), &out_ino) == 0)
    return true;
  const size_t sl = np.find_last_of('/');
  const std::string parent_p = (sl == 0) ? "/" : np.substr(0, sl);
  const std::string base = np.substr(sl + 1);
  uint64_t parent_ino = NTFS_ROOT_INODE;
  if (!ensure_ntfs_dir_locked(v, parent_p, parent_ino, err))
    return false;
  const int rc = ntfs_mkdir(v, parent_ino, base.c_str(),
                            static_cast<int64_t>(std::time(nullptr)), &out_ino);
  if (rc != 0 && rc != -EEXIST) {
    err = "ntfs_mkdir failed";
    return false;
  }
  return ntfs_lookup(v, np.c_str(), &out_ino) == 0;
}

bool copy_local_to_ntfs_locked(ntfs_vol_t *v, const std::string &local_src,
                               const std::string &ntfs_dest_dir,
                               const std::string &name_override, bool is_dir,
                               std::string &err) {
  struct stat st {};
  if (::stat(local_src.c_str(), &st) != 0) {
    err = "Local source not found";
    return false;
  }
  const size_t sl = local_src.find_last_of('/');
  const std::string nm =
      !name_override.empty() ? name_override
                             : (sl == std::string::npos ? local_src : local_src.substr(sl + 1));
  const std::string target_p =
      (norm_sub(ntfs_dest_dir) == "/" ? "" : norm_sub(ntfs_dest_dir)) + "/" + nm;

  if (S_ISDIR(st.st_mode) || is_dir) {
    uint64_t dir_ino = 0;
    if (!ensure_ntfs_dir_locked(v, target_p, dir_ino, err))
      return false;
    DIR *d = ::opendir(local_src.c_str());
    if (!d) {
      err = "Cannot open local folder";
      return false;
    }
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (de->d_name[0] == '.' &&
          (de->d_name[1] == '\0' ||
           (de->d_name[1] == '.' && de->d_name[2] == '\0')))
        continue;
      const std::string sub_l = local_src + "/" + de->d_name;
      struct stat subst {};
      if (::stat(sub_l.c_str(), &subst) != 0)
        continue;
      if (!copy_local_to_ntfs_locked(v, sub_l, target_p, de->d_name,
                                     S_ISDIR(subst.st_mode), err)) {
        ::closedir(d);
        return false;
      }
    }
    ::closedir(d);
    return true;
  }

  uint64_t parent_ino = NTFS_ROOT_INODE;
  if (!ensure_ntfs_dir_locked(v, ntfs_dest_dir, parent_ino, err))
    return false;
  const int rfd = ::open(local_src.c_str(), O_RDONLY);
  if (rfd < 0) {
    err = "Failed to open local file";
    return false;
  }
  ntfs_wfile_t *wf = nullptr;
  const int crc = ntfs_create(v, parent_ino, nm.c_str(),
                              static_cast<uint64_t>(st.st_size),
                              static_cast<int64_t>(st.st_mtime), &wf);
  if (crc != 0 || !wf) {
    ::close(rfd);
    err = (crc == -EEXIST) ? "File already exists on NTFS" : "ntfs_create failed";
    return false;
  }
  std::vector<char> buf(256u * 1024u);
  ssize_t nr = 0;
  bool ok = true;
  while ((nr = ::read(rfd, buf.data(), buf.size())) > 0) {
    if (ntfs_wwrite(wf, buf.data(), static_cast<size_t>(nr)) != 0) {
      ok = false;
      break;
    }
  }
  if (nr < 0)
    ok = false;
  ::close(rfd);
  if (ntfs_wclose(wf) != 0)
    ok = false;
  if (!ok) {
    (void)ntfs_unlink(v, parent_ino, nm.c_str());
    (void)ntfs_sync(v);
    err = "Write to NTFS failed";
    return false;
  }
  if (ntfs_sync(v) != 0) {
    err = "NTFS sync failed after write";
    return false;
  }
  return true;
}

bool remove_ntfs_locked(ntfs_vol_t *v, const std::string &ntfs_path,
                        std::string &err) {
  const std::string np = norm_sub(ntfs_path);
  if (np == "/") {
    err = "Cannot delete NTFS root";
    return false;
  }
  uint64_t ino = 0;
  if (ntfs_lookup(v, np.c_str(), &ino) != 0) {
    err = "NTFS path not found";
    return false;
  }
  ntfs_stat_t st{};
  if (ntfs_stat(v, ino, &st) == 0 && st.is_dir) {
    std::vector<NtfsEntry> ents;
    DirCollect dc{&ents};
    if (ntfs_readdir(v, ino, readdir_cb, &dc) == 0) {
      for (const auto &e : ents) {
        if (!remove_ntfs_locked(v, np + "/" + e.name, err))
          return false;
      }
    }
  }
  const size_t sl = np.find_last_of('/');
  const std::string parent_p = (sl == 0) ? "/" : np.substr(0, sl);
  const std::string base = np.substr(sl + 1);
  uint64_t parent_ino = NTFS_ROOT_INODE;
  if (ntfs_lookup(v, parent_p.c_str(), &parent_ino) != 0) {
    err = "Parent folder not found";
    return false;
  }
  if (ntfs_unlink(v, parent_ino, base.c_str()) != 0) {
    err = "ntfs_unlink failed";
    return false;
  }
  if (ntfs_sync(v) != 0) {
    err = "NTFS sync failed after unlink";
    return false;
  }
  return true;
}

} // namespace

int rescan(bool force) {
  std::lock_guard<std::mutex> lock(g_mu);
  if (force) {
    for (auto &v : g_vols) {
      if (v.vol)
        ntfs_umount(v.vol);
    }
    g_vols.clear();
  }

  auto already_mounted = [&](const std::string &dev_tag) -> bool {
    for (const auto &v : g_vols) {
      if (v.device == dev_tag)
        return true;
    }
    return false;
  };

  for (int i = 0; i < 8; ++i) {
    char dev[32]{};
    std::snprintf(dev, sizeof(dev), "/dev/da%d", i);
    struct stat st {};
    if (::stat(dev, &st) != 0)
      continue;
    bdev_t *b = bdev_open(dev);
    if (!b)
      continue;
    part_t parts[PART_MAX]{};
    const int np = part_scan(b, parts, PART_MAX);
    for (int pi = 0; pi < np; ++pi) {
      char tag[64]{};
      std::snprintf(tag, sizeof(tag), "%s#p%d", dev, parts[pi].index);
      if (already_mounted(tag))
        continue;
      bdev_t *slice = bdev_slice(b, parts[pi].offset, parts[pi].size);
      if (!slice)
        continue;
      if (!part_is_ntfs(slice)) {
        bdev_close(slice);
        continue;
      }
      ntfs_vol_t *nv = nullptr;
      char err[128]{};
      if (ntfs_mount(slice, &nv, err, sizeof(err)) != 0 || !nv) {
        bdev_close(slice);
        continue;
      }
      ntfs_info_t info{};
      ntfs_get_info(nv, &info);
      uint64_t free_b = 0;
      (void)ntfs_free_bytes(nv, &free_b);
      MountedVol mv{};
      mv.id = "ntfs" + std::to_string(g_next_id++);
      mv.device = tag;
      mv.label = info.label[0] ? info.label : ("NTFS Drive " + mv.id);
      mv.vol = nv;
      mv.total_bytes = info.total_bytes;
      mv.free_bytes = free_b;
      g_vols.push_back(std::move(mv));
    }
    bdev_close(b);
  }
  return static_cast<int>(g_vols.size());
}

std::vector<NtfsVolumeInfo> list_volumes() {
  std::lock_guard<std::mutex> lock(g_mu);
  std::vector<NtfsVolumeInfo> out;
  for (const auto &v : g_vols) {
    NtfsVolumeInfo vi{};
    vi.id = v.id;
    vi.label = v.label;
    vi.device = v.device;
    vi.total_bytes = v.total_bytes;
    vi.free_bytes = v.free_bytes;
    vi.writable = (v.vol && ntfs_is_writable(v.vol) != 0);
    out.push_back(std::move(vi));
  }
  return out;
}

bool list_dir(const std::string &vol_id, const std::string &sub_path,
              std::vector<NtfsEntry> &out, std::string &err) {
  std::lock_guard<std::mutex> lock(g_mu);
  out.clear();
  ntfs_vol_t *v = find_vol_locked(vol_id);
  if (!v) {
    err = "NTFS volume not mounted";
    return false;
  }
  const std::string np = norm_sub(sub_path);
  uint64_t ino = NTFS_ROOT_INODE;
  if (ntfs_lookup(v, np.c_str(), &ino) != 0) {
    err = "NTFS path not found";
    return false;
  }
  DirCollect dc{&out};
  if (ntfs_readdir(v, ino, readdir_cb, &dc) != 0) {
    err = "Failed to read NTFS directory";
    return false;
  }
  return true;
}

bool stream_to_http_fd(int sock_fd, const std::string &vol_id,
                       const std::string &sub_path, bool as_download,
                       const std::string &range_hdr) {
  std::lock_guard<std::mutex> lock(g_mu);
  ntfs_vol_t *v = find_vol_locked(vol_id);
  if (!v)
    return false;
  const std::string np = norm_sub(sub_path);
  uint64_t ino = 0;
  if (ntfs_lookup(v, np.c_str(), &ino) != 0)
    return false;
  ntfs_file_t *nf = nullptr;
  if (ntfs_open(v, ino, &nf) != 0 || !nf)
    return false;
  const uint64_t tot = ntfs_file_size(nf);
  uint64_t start = 0;
  uint64_t end = tot > 0 ? tot - 1 : 0;
  bool is_partial = false;
  if (!range_hdr.empty() && range_hdr.rfind("bytes=", 0) == 0 && tot > 0) {
    const std::string spec = range_hdr.substr(6);
    const size_t dash = spec.find('-');
    if (dash != std::string::npos) {
      const std::string s0 = spec.substr(0, dash);
      const std::string s1 = spec.substr(dash + 1);
      if (!s0.empty())
        start = std::strtoull(s0.c_str(), nullptr, 10);
      if (!s1.empty())
        end = std::strtoull(s1.c_str(), nullptr, 10);
      if (start < tot) {
        if (end >= tot)
          end = tot - 1;
        if (start <= end)
          is_partial = true;
      }
    }
  }
  const uint64_t send_len = (tot == 0) ? 0 : (end - start + 1);
  const size_t sl = np.find_last_of('/');
  const std::string fname = (sl == std::string::npos) ? "file.bin" : np.substr(sl + 1);
  char hdr[512]{};
  if (is_partial) {
    std::snprintf(hdr, sizeof(hdr),
                  "HTTP/1.1 206 Partial Content\r\nContent-Type: application/octet-stream\r\n"
                  "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
                  "Content-Length: %llu\r\nConnection: close\r\n\r\n",
                  static_cast<unsigned long long>(start),
                  static_cast<unsigned long long>(end),
                  static_cast<unsigned long long>(tot),
                  static_cast<unsigned long long>(send_len));
  } else {
    std::snprintf(hdr, sizeof(hdr),
                  "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
                  "Accept-Ranges: bytes\r\nContent-Disposition: %s; filename=\"%s\"\r\n"
                  "Content-Length: %llu\r\nConnection: close\r\n\r\n",
                  as_download ? "attachment" : "inline", fname.c_str(),
                  static_cast<unsigned long long>(send_len));
  }
  (void)send_all_sock(sock_fd, hdr, std::strlen(hdr));
  std::vector<char> buf(256u * 1024u);
  uint64_t off = start;
  uint64_t left = send_len;
  while (left > 0) {
    const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), left));
    const ssize_t nr = ntfs_pread(nf, buf.data(), want, off);
    if (nr <= 0)
      break;
    if (!send_all_sock(sock_fd, buf.data(), static_cast<size_t>(nr)))
      break;
    off += static_cast<uint64_t>(nr);
    left -= static_cast<uint64_t>(nr);
  }
  ntfs_close(nf);
  return true;
}

bool copy_to_local(const std::string &vol_id, const std::string &ntfs_path,
                   const std::string &local_dest, bool is_dir,
                   std::string &err) {
  std::lock_guard<std::mutex> lock(g_mu);
  ntfs_vol_t *v = find_vol_locked(vol_id);
  if (!v) {
    err = "NTFS volume not mounted";
    return false;
  }
  return copy_ntfs_to_local_locked(v, ntfs_path, local_dest, is_dir, err);
}

bool copy_from_local(const std::string &local_src, const std::string &vol_id,
                     const std::string &ntfs_dest_dir, bool is_dir,
                     std::string &err) {
  std::lock_guard<std::mutex> lock(g_mu);
  ntfs_vol_t *v = find_vol_locked(vol_id);
  if (!v) {
    err = "NTFS volume not mounted";
    return false;
  }
  if (!ntfs_is_writable(v)) {
    char werr[128]{};
    if (ntfs_enable_write(v, werr, sizeof(werr)) != 0) {
      err = werr[0] ? werr : "NTFS volume is read-only (unclean Windows eject?)";
      return false;
    }
  }
  return copy_local_to_ntfs_locked(v, local_src, ntfs_dest_dir, "", is_dir, err);
}

bool make_dir(const std::string &vol_id, const std::string &ntfs_path,
              std::string &err) {
  std::lock_guard<std::mutex> lock(g_mu);
  ntfs_vol_t *v = find_vol_locked(vol_id);
  if (!v) {
    err = "NTFS volume not mounted";
    return false;
  }
  if (!ntfs_is_writable(v)) {
    char werr[128]{};
    if (ntfs_enable_write(v, werr, sizeof(werr)) != 0) {
      err = werr[0] ? werr : "NTFS volume is read-only";
      return false;
    }
  }
  uint64_t ino = 0;
  const bool ok = ensure_ntfs_dir_locked(v, ntfs_path, ino, err);
  if (ok && ntfs_sync(v) != 0) {
    err = "NTFS sync failed after mkdir";
    return false;
  }
  return ok;
}

bool remove_path(const std::string &vol_id, const std::string &ntfs_path,
                 std::string &err) {
  std::lock_guard<std::mutex> lock(g_mu);
  ntfs_vol_t *v = find_vol_locked(vol_id);
  if (!v) {
    err = "NTFS volume not mounted";
    return false;
  }
  if (!ntfs_is_writable(v)) {
    char werr[128]{};
    if (ntfs_enable_write(v, werr, sizeof(werr)) != 0) {
      err = werr[0] ? werr : "NTFS volume is read-only";
      return false;
    }
  }
  return remove_ntfs_locked(v, ntfs_path, err);
}

bool enable_write(const std::string &vol_id, std::string &err) {
  std::lock_guard<std::mutex> lock(g_mu);
  ntfs_vol_t *v = find_vol_locked(vol_id);
  if (!v) {
    err = "NTFS volume not mounted";
    return false;
  }
  char werr[128]{};
  if (ntfs_enable_write(v, werr, sizeof(werr)) != 0) {
    err = werr[0] ? werr : "Cannot enable write on NTFS volume";
    return false;
  }
  return true;
}

bool eject_volume(const std::string &vol_id) {
  std::lock_guard<std::mutex> lock(g_mu);
  for (auto it = g_vols.begin(); it != g_vols.end(); ++it) {
    if (it->id == vol_id) {
      if (it->vol) {
        if (ntfs_sync(it->vol) != 0)
          LOG_WARN("[ntfs] ntfs_sync failed while ejecting %s", vol_id.c_str());
        ntfs_umount(it->vol);
      }
      g_vols.erase(it);
      return true;
    }
  }
  return false;
}

void unmount_all() {
  std::lock_guard<std::mutex> lock(g_mu);
  if (g_vols.empty())
    return;
  LOG_INFO("[ntfs] Flushing and unmounting %zu NTFS volume(s)", g_vols.size());
  for (auto &entry : g_vols) {
    if (entry.vol) {
      if (ntfs_sync(entry.vol) != 0) {
        LOG_WARN("[ntfs] ntfs_sync failed on %s during unmount_all",
                 entry.id.c_str());
      }
      ntfs_umount(entry.vol);
      entry.vol = nullptr;
    }
  }
  g_vols.clear();
}

} // namespace max::daemon::ntfs_mgr
