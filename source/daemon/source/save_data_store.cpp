/* Copyright (C) 2026 MaxHEN
 *
 * Deep SaveDataStore module implementation.
 */
#include "save_data_store.hpp"

#include <max/tree.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace max::daemon {
namespace {

constexpr const char *kSaveSubdirs[] = {
    "savedata_prospero",
    "savedata_prospero_meta",
    "savedata",
    "savedata_meta",
};

struct SaveDirPair {
  const char *data_sub;
  const char *meta_sub;
};

constexpr SaveDirPair kSavePairs[] = {
    {"savedata_prospero", "savedata_prospero_meta"},
    {"savedata", "savedata_meta"},
};

void mkdir_p(const std::string &path) {
  std::string cur;
  for (size_t i = 0; i < path.size(); ++i) {
    cur += path[i];
    if (path[i] == '/' && cur.size() > 1)
      (void)::mkdir(cur.c_str(), 0777);
  }
  if (!cur.empty())
    (void)::mkdir(cur.c_str(), 0777);
}

void fsync_tree_dirs(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string child = dir + "/" + de->d_name;
    struct stat st {};
    if (::stat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
      fsync_tree_dirs(child);
  }
  ::closedir(d);
  SaveDataStore::fsync_dir(dir);
}



bool is_safe_tar_relpath(const std::string &rel) {
  if (rel.empty() || rel[0] == '/')
    return false;
  if (rel.find('\0') != std::string::npos)
    return false;
  size_t pos = 0;
  while (pos < rel.size()) {
    const size_t next = rel.find('/', pos);
    const size_t len =
        (next == std::string::npos) ? (rel.size() - pos) : (next - pos);
    if (len == 2 && rel[pos] == '.' && rel[pos + 1] == '.')
      return false;
    if (next == std::string::npos)
      break;
    pos = next + 1;
  }
  return true;
}

void write_octal(char *dst, size_t width, uint64_t val) {
  std::memset(dst, '0', width - 1);
  dst[width - 1] = '\0';
  size_t pos = width - 1;
  while (pos > 0 && val > 0) {
    --pos;
    dst[pos] = static_cast<char>('0' + (val & 7u));
    val >>= 3;
  }
}

uint64_t parse_octal(const char *src, size_t len) {
  uint64_t val = 0;
  size_t i = 0;
  while (i < len && (src[i] == ' ' || src[i] == '\0'))
    ++i;
  while (i < len && src[i] >= '0' && src[i] <= '7') {
    val = (val << 3) | static_cast<uint64_t>(src[i] - '0');
    ++i;
  }
  return val;
}

bool verify_tar_checksum(const char hdr[512]) {
  const uint64_t stored = parse_octal(hdr + 148, 8);
  uint64_t unsigned_sum = 0;
  for (int i = 0; i < 512; ++i) {
    const unsigned char b =
        (i >= 148 && i < 156) ? static_cast<unsigned char>(' ')
                              : static_cast<unsigned char>(hdr[i]);
    unsigned_sum += b;
  }
  return stored == unsigned_sum;
}

bool write_all(int fd, const void *buf, size_t len) {
  const auto *p = static_cast<const uint8_t *>(buf);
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

bool read_all(int fd, void *buf, size_t len) {
  auto *p = static_cast<uint8_t *>(buf);
  size_t off = 0;
  while (off < len) {
    const ssize_t n = ::read(fd, p + off, len - off);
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

bool write_tar_header(int out_fd, const std::string &rel_name, char typeflag,
                      uint64_t size, mode_t mode, time_t mtime) {
  if (rel_name.empty() || rel_name.size() >= 100)
    return false;
  char hdr[512]{};
  std::memcpy(hdr, rel_name.data(), rel_name.size());
  write_octal(hdr + 100, 8, static_cast<uint64_t>(mode & 0777));
  write_octal(hdr + 108, 8, 0);
  write_octal(hdr + 116, 8, 0);
  write_octal(hdr + 124, 12, size);
  write_octal(hdr + 136, 12, static_cast<uint64_t>(mtime));
  std::memset(hdr + 148, ' ', 8);
  hdr[156] = typeflag;
  std::memcpy(hdr + 257, "ustar", 6);
  hdr[263] = '0';
  hdr[264] = '0';
  uint32_t csum = 0;
  for (int i = 0; i < 512; ++i)
    csum += static_cast<unsigned char>(hdr[i]);
  write_octal(hdr + 148, 7, csum);
  hdr[155] = ' ';
  return write_all(out_fd, hdr, sizeof(hdr));
}

bool tar_walk_dir(int out_fd, const std::string &abs_dir,
                  const std::string &rel_prefix, std::vector<char> &buf) {
  DIR *d = ::opendir(abs_dir.c_str());
  if (!d)
    return false;
  std::vector<std::string> names;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    names.emplace_back(de->d_name);
  }
  ::closedir(d);
  std::sort(names.begin(), names.end());

  for (const auto &name : names) {
    const std::string full = abs_dir + "/" + name;
    const std::string rel = rel_prefix.empty() ? name : (rel_prefix + "/" + name);
    struct stat st {};
    if (::stat(full.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      if (!write_tar_header(out_fd, rel + "/", '5', 0, st.st_mode, st.st_mtime))
        return false;
      if (!tar_walk_dir(out_fd, full, rel, buf))
        return false;
    } else if (S_ISREG(st.st_mode)) {
      const uint64_t sz = static_cast<uint64_t>(st.st_size);
      if (!write_tar_header(out_fd, rel, '0', sz, st.st_mode, st.st_mtime))
        return false;
      const int in_fd = ::open(full.c_str(), O_RDONLY);
      if (in_fd < 0)
        return false;
      uint64_t rem = sz;
      while (rem > 0) {
        const size_t want = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
        if (!read_all(in_fd, buf.data(), want) || !write_all(out_fd, buf.data(), want)) {
          ::close(in_fd);
          return false;
        }
        rem -= want;
      }
      ::close(in_fd);
      const size_t pad = static_cast<size_t>((512u - (sz % 512u)) % 512u);
      if (pad > 0) {
        char zeros[512]{};
        if (!write_all(out_fd, zeros, pad))
          return false;
      }
    }
  }
  return true;
}

bool copy_dir_recursive_buf(const std::string &src, const std::string &dst,
                            std::vector<char> &buf) {
  DIR *d = ::opendir(src.c_str());
  if (!d)
    return false;
  mkdir_p(dst);
  bool ok = true;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string sp = src + "/" + de->d_name;
    const std::string dp = dst + "/" + de->d_name;
    struct stat st {};
    if (::stat(sp.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      if (!copy_dir_recursive_buf(sp, dp, buf))
        ok = false;
    } else if (S_ISREG(st.st_mode)) {
      const int rfd = ::open(sp.c_str(), O_RDONLY);
      if (rfd < 0) {
        ok = false;
        continue;
      }
      const std::string tmp_dp = dp + ".maxtmp";
      const int wfd = ::open(tmp_dp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (wfd < 0) {
        ::close(rfd);
        ok = false;
        continue;
      }
      bool file_ok = true;
      ssize_t n = 0;
      while ((n = ::read(rfd, buf.data(), buf.size())) > 0) {
        if (!write_all(wfd, buf.data(), static_cast<size_t>(n))) {
          file_ok = false;
          break;
        }
      }
      if (n < 0)
        file_ok = false;
      if (file_ok && ::fsync(wfd) != 0)
        file_ok = false;
      if (::close(wfd) != 0)
        file_ok = false;
      ::close(rfd);
      if (file_ok && ::rename(tmp_dp.c_str(), dp.c_str()) != 0)
        file_ok = false;
      if (!file_ok) {
        (void)::unlink(tmp_dp.c_str());
        ok = false;
      }
    }
  }
  ::closedir(d);
  if (ok)
    SaveDataStore::fsync_dir(dst);
  return ok;
}

} // namespace

SaveDataStore::SaveDataStore(std::string home_root, std::string vault_root)
    : home_root_(std::move(home_root)), vault_root_(std::move(vault_root)) {}

bool SaveDataStore::is_valid_title_id(const std::string &tid) {
  if (tid.size() != 9)
    return false;
  for (size_t i = 0; i < 4; ++i) {
    if (!std::isupper(static_cast<unsigned char>(tid[i])))
      return false;
  }
  for (size_t i = 4; i < 9; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(tid[i])))
      return false;
  }
  return true;
}

bool SaveDataStore::is_safe_token(const std::string &tok) {
  if (tok.empty() || tok.size() > 64)
    return false;
  for (unsigned char c : tok) {
    if (!(std::isalnum(c) || c == '_' || c == '-'))
      return false;
  }
  return true;
}

bool SaveDataStore::dir_has_files(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return false;
  bool found = false;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    found = true;
    break;
  }
  ::closedir(d);
  return found;
}

uint64_t SaveDataStore::dir_size_bytes(const std::string &dir) {
  DIR *d = ::opendir(dir.c_str());
  if (!d)
    return 0;
  uint64_t tot = 0;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    const std::string p = dir + "/" + de->d_name;
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode))
      tot += dir_size_bytes(p);
    else if (S_ISREG(st.st_mode))
      tot += static_cast<uint64_t>(st.st_size);
  }
  ::closedir(d);
  return tot;
}

uint64_t SaveDataStore::fingerprint(const std::string &dir_path) {
  DIR *d = ::opendir(dir_path.c_str());
  if (!d)
    return 0;
  std::vector<std::string> names;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
      continue;
    names.emplace_back(de->d_name);
  }
  ::closedir(d);
  std::sort(names.begin(), names.end());

  uint64_t sig = 1469598103934665603ULL;
  for (const auto &name : names) {
    const std::string full = dir_path + "/" + name;
    struct stat st {};
    if (::stat(full.c_str(), &st) != 0)
      continue;
    for (unsigned char c : name) {
      sig ^= c;
      sig *= 1099511628211ULL;
    }
    if (S_ISDIR(st.st_mode)) {
      sig ^= fingerprint(full);
      sig *= 1099511628211ULL;
    } else if (S_ISREG(st.st_mode)) {
      sig ^= static_cast<uint64_t>(st.st_size) ^
             (static_cast<uint64_t>(st.st_mtime) << 20);
      sig *= 1099511628211ULL;
    }
  }
  return sig;
}

bool SaveDataStore::copy_dir_recursive(const std::string &src,
                                       const std::string &dst) {
  std::vector<char> buf(32768);
  return copy_dir_recursive_buf(src, dst, buf);
}

std::vector<std::string> SaveDataStore::list_profiles() const {
  std::vector<std::string> out;
  DIR *hd = ::opendir(home_root_.c_str());
  if (!hd)
    return out;
  struct dirent *de = nullptr;
  while ((de = ::readdir(hd)) != nullptr) {
    if (de->d_name[0] == '.')
      continue;
    const std::string uid = de->d_name;
    if (!is_safe_token(uid))
      continue;
    struct stat st {};
    if (::stat((home_root_ + "/" + uid).c_str(), &st) == 0 &&
        S_ISDIR(st.st_mode)) {
      out.push_back(uid);
    }
  }
  ::closedir(hd);
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<SaveEntry>
SaveDataStore::list_saves(const std::string &uid_filter) const {
  std::vector<SaveEntry> out;
  const std::vector<std::string> uids =
      uid_filter.empty() ? list_profiles()
                         : (is_safe_token(uid_filter)
                                ? std::vector<std::string>{uid_filter}
                                : std::vector<std::string>{});
  for (const auto &uid : uids) {
    for (const char *sub : kSaveSubdirs) {
      const std::string root = home_root_ + "/" + uid + "/" + sub;
      DIR *sd = ::opendir(root.c_str());
      if (!sd)
        continue;
      struct dirent *tde = nullptr;
      while ((tde = ::readdir(sd)) != nullptr) {
        if (tde->d_name[0] == '.')
          continue;
        const std::string tid = tde->d_name;
        if (!is_valid_title_id(tid))
          continue;
        const std::string full = root + "/" + tid;
        struct stat st {};
        if (::stat(full.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
          continue;
        if (!dir_has_files(full))
          continue;
        SaveEntry e{};
        e.uid = uid;
        e.title_id = tid;
        e.subdir = sub;
        e.path = full;
        e.is_ps5 = (std::strncmp(sub, "savedata_prospero", 17) == 0);
        e.size_bytes = dir_size_bytes(full);
        out.push_back(std::move(e));
      }
      ::closedir(sd);
    }
  }
  return out;
}

std::string
SaveDataStore::resolve_primary_save_dir(const std::string &uid,
                                        const std::string &title_id) const {
  if (!is_safe_token(uid) || !is_valid_title_id(title_id))
    return {};
  for (const char *sub : kSaveSubdirs) {
    const std::string cand = home_root_ + "/" + uid + "/" + sub + "/" + title_id;
    struct stat st {};
    if (::stat(cand.c_str(), &st) == 0 && S_ISDIR(st.st_mode))
      return cand;
  }
  return {};
}

// Atomically stage a coupled (savedata + savedata_meta) pair into a sibling
// staging directory and swap it into dst_base so a mid-copy crash never leaves
// mixed-generation saves or stale orphan files.
bool sync_pair_atomic(const std::string &live_sd, const std::string &live_md,
                      const char *data_sub, const char *meta_sub,
                      const std::string &dst_base) {
  static std::atomic<uint32_t> s_stage_seq{0};
  const std::string suffix =
      "." + std::to_string(static_cast<long>(::getpid())) + "." +
      std::to_string(s_stage_seq.fetch_add(1, std::memory_order_relaxed));
  const std::string stage = dst_base + ".stage" + suffix;
  const std::string old = dst_base + ".old" + suffix;

  const size_t sl = dst_base.find_last_of('/');
  if (sl != std::string::npos && sl > 0)
    mkdir_p(dst_base.substr(0, sl));

  bool ok = SaveDataStore::copy_dir_recursive(live_sd, stage + "/" + data_sub);
  if (ok && SaveDataStore::dir_has_files(live_md)) {
    ok = SaveDataStore::copy_dir_recursive(live_md, stage + "/" + meta_sub);
  }
  if (!ok) {
    (void)rmtree(stage.c_str());
    return false;
  }

  struct stat st {};
  const bool had_dst = (::stat(dst_base.c_str(), &st) == 0);
  if (had_dst && ::rename(dst_base.c_str(), old.c_str()) != 0) {
    (void)rmtree(stage.c_str());
    return false;
  }
  if (::rename(stage.c_str(), dst_base.c_str()) != 0) {
    if (had_dst)
      (void)::rename(old.c_str(), dst_base.c_str());
    (void)rmtree(stage.c_str());
    return false;
  }
  if (had_dst)
    (void)rmtree(old.c_str());
  if (sl != std::string::npos) {
    const std::string parent = (sl == 0) ? "/" : dst_base.substr(0, sl);
    const int dfd = ::open(parent.c_str(), O_RDONLY);
    if (dfd >= 0) {
      (void)::fsync(dfd);
      ::close(dfd);
    }
  }
  return true;
}

bool usb_has_headroom(const std::string &usb_root) {
  struct statvfs sv {};
  if (::statvfs(usb_root.c_str(), &sv) != 0)
    return false;
  const uint64_t avail =
      static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
  return avail >= (64ull * 1024ull * 1024ull);
}

VaultSyncResult
SaveDataStore::sync_title_to_vault(const std::string &title_id,
                                   bool allow_restore,
                                   const std::string &usb_vault_root) const {
  VaultSyncResult res{};
  if (!is_valid_title_id(title_id))
    return res;

  for (const auto &uid : list_profiles()) {
    const std::string vault_base = vault_root_ + "/" + uid + "/" + title_id;
    for (const auto &pair : kSavePairs) {
      const std::string live_sd =
          home_root_ + "/" + uid + "/" + pair.data_sub + "/" + title_id;
      const std::string live_md =
          home_root_ + "/" + uid + "/" + pair.meta_sub + "/" + title_id;
      const std::string vault_sd = vault_base + "/" + pair.data_sub;
      const std::string vault_md = vault_base + "/" + pair.meta_sub;

      if (dir_has_files(live_sd)) {
        if (allow_restore)
          continue; // Skip slow backup copy on synchronous game-launch path.
        const bool ok_sync = sync_pair_atomic(live_sd, live_md, pair.data_sub,
                                              pair.meta_sub, vault_base);
        if (ok_sync) {
          if (!usb_vault_root.empty() && usb_has_headroom(usb_vault_root)) {
            const std::string usb_base =
                usb_vault_root + "/" + uid + "/" + title_id;
            (void)sync_pair_atomic(live_sd, live_md, pair.data_sub,
                                   pair.meta_sub, usb_base);
          }
          ++res.synced_profiles;
        }
      } else if (allow_restore && dir_has_files(vault_sd)) {
        bool ok_rest = copy_dir_recursive(vault_sd, live_sd);
        if (ok_rest && dir_has_files(vault_md))
          ok_rest = copy_dir_recursive(vault_md, live_md);
        if (ok_rest)
          ++res.restored_profiles;
      }
    }
  }
  return res;
}

int SaveDataStore::sync_all_to_vault() const {
  int count = 0;
  for (const auto &uid : list_profiles()) {
    for (const auto &pair : kSavePairs) {
      const std::string sd_root = home_root_ + "/" + uid + "/" + pair.data_sub;
      DIR *sd = ::opendir(sd_root.c_str());
      if (!sd)
        continue;
      struct dirent *tde = nullptr;
      while ((tde = ::readdir(sd)) != nullptr) {
        if (tde->d_name[0] == '.')
          continue;
        const std::string tid = tde->d_name;
        if (!is_valid_title_id(tid))
          continue;
        const std::string live_sd = sd_root + "/" + tid;
        if (!dir_has_files(live_sd))
          continue;
        const std::string vault_base = vault_root_ + "/" + uid + "/" + tid;
        const std::string live_md =
            home_root_ + "/" + uid + "/" + pair.meta_sub + "/" + tid;
        if (sync_pair_atomic(live_sd, live_md, pair.data_sub, pair.meta_sub,
                             vault_base))
          ++count;
      }
      ::closedir(sd);
    }
  }
  return count;
}

int SaveDataStore::mirror_vault_to_usb(const std::string &usb_vault_root) const {
  if (usb_vault_root.empty())
    return -1;
  mkdir_p(usb_vault_root);
  if (!usb_has_headroom(usb_vault_root))
    return -1;
  int count = 0;
  DIR *vd = ::opendir(vault_root_.c_str());
  if (!vd)
    return 0;
  struct dirent *ude = nullptr;
  while ((ude = ::readdir(vd)) != nullptr) {
    if (ude->d_name[0] == '.')
      continue;
    const std::string uid = ude->d_name;
    const std::string upath = vault_root_ + "/" + uid;
    DIR *td = ::opendir(upath.c_str());
    if (!td)
      continue;
    struct dirent *tde = nullptr;
    while ((tde = ::readdir(td)) != nullptr) {
      if (tde->d_name[0] == '.')
        continue;
      const std::string tid = tde->d_name;
      if (!is_valid_title_id(tid))
        continue;
      if (copy_dir_recursive(upath + "/" + tid,
                             usb_vault_root + "/" + uid + "/" + tid)) {
        ++count;
      }
    }
    ::closedir(td);
  }
  ::closedir(vd);
  return count;
}

bool SaveDataStore::archive_tar(const std::string &src_dir,
                                const std::string &tar_path) {
  const int out_fd = ::open(tar_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
  if (out_fd < 0)
    return false;
  std::vector<char> buf(32768);
  bool ok = tar_walk_dir(out_fd, src_dir, "", buf);
  if (ok) {
    char trailer[1024]{};
    ok = write_all(out_fd, trailer, sizeof(trailer));
  }
  if (ok && ::fsync(out_fd) != 0)
    ok = false;
  if (::close(out_fd) != 0)
    ok = false;
  if (!ok)
    (void)::unlink(tar_path.c_str());
  return ok;
}

bool SaveDataStore::extract_tar(const std::string &tar_path,
                                const std::string &dst_dir) {
  if (dst_dir.empty())
    return false;
  const int in_fd = ::open(tar_path.c_str(), O_RDONLY);
  if (in_fd < 0)
    return false;

  std::string clean_dst = dst_dir;
  while (clean_dst.size() > 1 && clean_dst.back() == '/')
    clean_dst.pop_back();
  static std::atomic<uint64_t> s_stage_seq{0};
  const std::string suffix = "." + std::to_string(static_cast<long long>(::getpid())) +
                             "." + std::to_string(s_stage_seq.fetch_add(1, std::memory_order_relaxed));
  const std::string stage_dir = clean_dst + ".stage" + suffix;
  const std::string bak_dir = clean_dst + ".bak" + suffix;
  (void)rmtree(stage_dir.c_str());
  mkdir_p(stage_dir);

  bool ok = true;
  bool saw_eof_trailer = false;
  char hdr[512];
  std::vector<char> buf(32768);
  while (read_all(in_fd, hdr, sizeof(hdr))) {
    bool all_zero = true;
    for (char c : hdr) {
      if (c != '\0') {
        all_zero = false;
        break;
      }
    }
    if (all_zero) {
      saw_eof_trailer = true;
      break;
    }
    if (!verify_tar_checksum(hdr)) {
      ok = false;
      break;
    }

    std::string rel(hdr, strnlen(hdr, 100));
    while (!rel.empty() && rel.back() == '/')
      rel.pop_back();
    const char typeflag = hdr[156];
    const uint64_t sz = parse_octal(hdr + 124, 12);
    const size_t pad = static_cast<size_t>((512u - (sz % 512u)) % 512u);

    if (!is_safe_tar_relpath(rel)) {
      ok = false;
      break;
    }
    const std::string full = stage_dir + "/" + rel;
    if (typeflag == '5') {
      mkdir_p(full);
    } else if (typeflag == '0' || typeflag == '\0') {
      const size_t sl = full.find_last_of('/');
      if (sl != std::string::npos)
        mkdir_p(full.substr(0, sl));
      const int out_fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
      if (out_fd < 0) {
        ok = false;
        break;
      }
      uint64_t rem = sz;
      while (rem > 0) {
        const size_t want = rem > buf.size() ? buf.size() : static_cast<size_t>(rem);
        if (!read_all(in_fd, buf.data(), want) ||
            !write_all(out_fd, buf.data(), want)) {
          ok = false;
          break;
        }
        rem -= want;
      }
      if (ok && ::fsync(out_fd) != 0)
        ok = false;
      if (::close(out_fd) != 0)
        ok = false;
      if (!ok)
        break;
      if (pad > 0 && !read_all(in_fd, buf.data(), pad)) {
        ok = false;
        break;
      }
    } else {
      uint64_t skip = sz + pad;
      while (skip > 0) {
        const size_t want = skip > buf.size() ? buf.size() : static_cast<size_t>(skip);
        if (!read_all(in_fd, buf.data(), want)) {
          ok = false;
          break;
        }
        skip -= want;
      }
      if (!ok)
        break;
    }
  }
  ::close(in_fd);

  if (!ok || !saw_eof_trailer) {
    (void)rmtree(stage_dir.c_str());
    return false;
  }

  fsync_tree_dirs(stage_dir);
  const size_t psl = clean_dst.find_last_of('/');
  const std::string parent =
      (psl == std::string::npos) ? "." : (psl == 0 ? "/" : clean_dst.substr(0, psl));

  struct stat dst_st {};
  const bool had_existing = (::lstat(clean_dst.c_str(), &dst_st) == 0);
  if (had_existing) {
    (void)rmtree(bak_dir.c_str());
    if (::rename(clean_dst.c_str(), bak_dir.c_str()) != 0) {
      (void)rmtree(stage_dir.c_str());
      return false;
    }
  }
  if (::rename(stage_dir.c_str(), clean_dst.c_str()) != 0) {
    if (had_existing)
      (void)::rename(bak_dir.c_str(), clean_dst.c_str());
    (void)rmtree(stage_dir.c_str());
    return false;
  }
  fsync_dir(parent);
  if (had_existing)
    (void)rmtree(bak_dir.c_str());
  return true;
}

void SaveDataStore::fsync_dir(const std::string &dir_path) {
  if (dir_path.empty())
    return;
  const int dfd = ::open(dir_path.c_str(), O_RDONLY);
  if (dfd >= 0) {
    (void)::fsync(dfd);
    ::close(dfd);
  }
}

const SaveDataStore &default_save_store() {
  static const SaveDataStore instance("/user/home", "/data/MaxHEN/save_vault");
  return instance;
}

} // namespace max::daemon
