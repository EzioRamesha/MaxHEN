#include "storage_analyzer.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_set>

namespace storage_analyzer {
namespace {

constexpr uint64_t kKiB = 1024ULL;
constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr std::time_t kHourSec = 3600;
constexpr std::time_t kWeekSec = 7 * 24 * 3600;
constexpr uint64_t kMinLogBytes = 1ULL * kMiB;
constexpr uint64_t kMinPartBytes = 64ULL * kKiB;

std::string to_lower(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool ends_with(const std::string &s, const std::string &tail) {
  return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

bool starts_with(const std::string &s, const std::string &head) {
  return s.size() >= head.size() && s.compare(0, head.size(), head) == 0;
}

bool is_title_id(const std::string &s) {
  if (s.size() != 9) return false;
  for (int i = 0; i < 4; ++i) {
    if (!std::isupper(static_cast<unsigned char>(s[i]))) return false;
  }
  for (int i = 4; i < 9; ++i) {
    if (!std::isdigit(static_cast<unsigned char>(s[i]))) return false;
  }
  return true;
}

std::string extract_embedded_title_id(const std::string &name) {
  if (name.size() < 9) return "";
  for (size_t i = 0; i + 9 <= name.size(); ++i) {
    const std::string sub = name.substr(i, 9);
    if (is_title_id(sub)) return sub;
  }
  return "";
}

std::string join_prefixed(const std::string &root_prefix, const std::string &virt) {
  if (root_prefix.empty()) return virt;
  if (virt.empty() || virt == "/") return root_prefix;
  if (virt[0] == '/') return root_prefix + virt;
  return root_prefix + "/" + virt;
}

bool is_safe_virt_path(const std::string &p) {
  if (p.empty() || p[0] != '/') return false;
  if (p.find("..") != std::string::npos) return false;
  return true;
}

uint64_t stat_disk_bytes(const struct stat &st) {
  if (st.st_blocks > 0) return static_cast<uint64_t>(st.st_blocks) * 512ULL;
  return static_cast<uint64_t>(st.st_size);
}

struct InodeKey {
  uint64_t dev = 0;
  uint64_t ino = 0;
  bool operator==(const InodeKey &o) const { return dev == o.dev && ino == o.ino; }
};

struct InodeHash {
  size_t operator()(const InodeKey &k) const {
    return std::hash<uint64_t>{}(k.dev) ^ (std::hash<uint64_t>{}(k.ino) * 0x9e3779b97f4a7c15ULL);
  }
};

struct WalkStats {
  uint64_t bytes = 0;
  uint64_t files = 0;
  uint64_t dirs = 0;
  int64_t max_mtime = 0;
};

bool record_reg_file(const struct stat &st,
                     std::unordered_set<InodeKey, InodeHash> &seen_inodes,
                     WalkStats &out) {
  if (st.st_nlink > 1) {
    const InodeKey ik{static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino)};
    if (!seen_inodes.insert(ik).second) return false;
  }
  ++out.files;
  out.bytes += stat_disk_bytes(st);
  if (static_cast<int64_t>(st.st_mtime) > out.max_mtime) {
    out.max_mtime = static_cast<int64_t>(st.st_mtime);
  }
  return true;
}

void walk_dir_same_dev(const std::string &dir_real,
                       uint64_t root_dev,
                       std::unordered_set<InodeKey, InodeHash> &seen_inodes,
                       WalkStats &out,
                       int depth = 0) {
  if (depth > 32) return;
  DIR *d = ::opendir(dir_real.c_str());
  if (!d) return;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) continue;
    const std::string child = dir_real + "/" + de->d_name;
    struct stat st {};
    if (::lstat(child.c_str(), &st) != 0) continue;
    if (static_cast<uint64_t>(st.st_dev) != root_dev) continue;
    if (S_ISLNK(st.st_mode)) continue;
    if (S_ISDIR(st.st_mode)) {
      ++out.dirs;
      walk_dir_same_dev(child, root_dev, seen_inodes, out, depth + 1);
    } else if (S_ISREG(st.st_mode)) {
      (void)record_reg_file(st, seen_inodes, out);
    }
  }
  ::closedir(d);
}

WalkStats measure_path_stats(const std::string &real_path,
                               std::unordered_set<InodeKey, InodeHash> &seen_inodes) {
  WalkStats ws;
  struct stat st {};
  if (::lstat(real_path.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) return ws;
  if (static_cast<int64_t>(st.st_mtime) > ws.max_mtime) {
    ws.max_mtime = static_cast<int64_t>(st.st_mtime);
  }
  if (S_ISDIR(st.st_mode)) {
    walk_dir_same_dev(real_path, static_cast<uint64_t>(st.st_dev), seen_inodes, ws, 0);
  } else if (S_ISREG(st.st_mode)) {
    (void)record_reg_file(st, seen_inodes, ws);
  }
  return ws;
}

std::string read_small_text(const std::string &real_path, size_t max_bytes = 65536) {
  const int fd = ::open(real_path.c_str(), O_RDONLY | O_NOFOLLOW);
  if (fd < 0) return "";
  std::string out;
  char buf[4096];
  ssize_t n = 0;
  while (out.size() < max_bytes && (n = ::read(fd, buf, sizeof(buf))) > 0) {
    out.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);
  return out;
}

std::string json_extract_string_field(const std::string &json, const char *key) {
  const std::string pat = std::string("\"") + key + "\"";
  size_t pos = json.find(pat);
  if (pos == std::string::npos) return "";
  pos = json.find(':', pos + pat.size());
  if (pos == std::string::npos) return "";
  pos = json.find('"', pos + 1);
  if (pos == std::string::npos) return "";
  ++pos;
  std::string val;
  while (pos < json.size() && json[pos] != '"') {
    if (json[pos] == '\\' && pos + 1 < json.size()) ++pos;
    val.push_back(json[pos++]);
  }
  return val;
}

std::string read_game_title(const std::string &root_prefix, const std::string &tid) {
  const std::string meta_candidates[] = {
      join_prefixed(root_prefix, "/user/appmeta/" + tid + "/param.json"),
      join_prefixed(root_prefix, "/system_data/priv/appmeta/" + tid + "/param.json"),
      join_prefixed(root_prefix, "/user/app/" + tid + "/sce_sys/param.json"),
      join_prefixed(root_prefix, "/data/homebrew/" + tid + "/sce_sys/param.json"),
  };
  for (const auto &p : meta_candidates) {
    const std::string txt = read_small_text(p);
    if (txt.empty()) continue;
    std::string title = json_extract_string_field(txt, "titleName");
    if (title.empty()) title = json_extract_string_field(txt, "title");
    if (!title.empty()) return title;
  }
  return tid;
}

std::string find_game_icon_virt(const std::string &root_prefix, const std::string &tid) {
  const char *cands[] = {
      "/user/appmeta/%s/icon0.png",
      "/system_data/priv/appmeta/%s/icon0.png",
      "/user/app/%s/sce_sys/icon0.png",
  };
  for (const char *fmt : cands) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), fmt, tid.c_str());
    struct stat st {};
    if (::lstat(join_prefixed(root_prefix, buf).c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
      return std::string(buf);
    }
  }
  return "";
}

bool is_update_residue_file(const char *name) {
  static const char *const kNames[] = {
      "delta.pkg",
      "latest.pbm",
      "latest.pbm.backup",
      "patch_disc.relocinfo",
      "latest_deltasource.map",
  };
  for (const char *n : kNames) {
    if (std::strcmp(name, n) == 0) return true;
  }
  return false;
}

bool is_all_digits(const std::string &s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

bool is_numeric_db_log(const std::string &lower_name) {
  if (!ends_with(lower_name, ".log")) return false;
  const std::string stem = lower_name.substr(0, lower_name.size() - 4);
  return is_all_digits(stem);
}

std::string normalize_log_base(std::string lower_name) {
  for (const char *tail : {".old", ".bak"}) {
    if (ends_with(lower_name, tail)) {
      lower_name.resize(lower_name.size() - std::strlen(tail));
      break;
    }
  }
  const size_t dot = lower_name.rfind('.');
  if (dot != std::string::npos && dot + 1 < lower_name.size()) {
    const std::string suffix = lower_name.substr(dot + 1);
    if (is_all_digits(suffix)) lower_name.resize(dot);
  }
  return lower_name;
}

bool is_safe_cleanup_root(const std::string &virt_path) {
  static const char *const kAllowedPrefixes[] = {
      "/data/",
      "/user/",
      "/mnt/ext0/",
      "/mnt/ext1/",
      "/mnt/usb",
  };
  for (const char *pre : kAllowedPrefixes) {
    if (starts_with(virt_path, pre)) return true;
  }
  return false;
}

bool rm_tree_same_dev(const std::string &real_path, uint64_t dev, int depth = 0) {
  if (depth > 32) return false;
  struct stat st {};
  if (::lstat(real_path.c_str(), &st) != 0) return errno == ENOENT;
  if (static_cast<uint64_t>(st.st_dev) != dev) return false;
  if (S_ISLNK(st.st_mode)) return false;
  if (!S_ISDIR(st.st_mode)) return ::unlink(real_path.c_str()) == 0;
  DIR *d = ::opendir(real_path.c_str());
  if (!d) return false;
  bool ok = true;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) continue;
    if (!rm_tree_same_dev(real_path + "/" + de->d_name, dev, depth + 1)) ok = false;
  }
  ::closedir(d);
  if (!ok) return false;
  return ::rmdir(real_path.c_str()) == 0;
}

constexpr const char *kAppRoots[] = {"/user/app", "/mnt/ext0/user/app", "/mnt/ext1/user/app"};

template <typename Fn>
void for_each_app_title(const std::string &root_prefix, Fn &&fn) {
  for (const char *ar : kAppRoots) {
    DIR *d = ::opendir(join_prefixed(root_prefix, ar).c_str());
    if (!d) continue;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (de->d_name[0] == '.') continue;
      if (!is_title_id(de->d_name)) continue;
      const std::string tid = de->d_name;
      const std::string virt = std::string(ar) + "/" + tid;
      const std::string real = join_prefixed(root_prefix, virt);
      fn(tid, virt, real, has_only_update_residue(real));
    }
    ::closedir(d);
  }
}

std::set<std::string> collect_installed_titles(const std::string &root_prefix) {
  std::set<std::string> installed;
  for_each_app_title(root_prefix, [&](const std::string &tid, const std::string &, const std::string &, bool residue) {
    if (!residue) installed.insert(tid);
  });
  return installed;
}

bool title_has_subarea(const std::string &root_prefix, const char *area, const std::string &tid) {
  const char *bases[] = {"/user", "/mnt/ext0/user", "/mnt/ext1/user"};
  for (const char *b : bases) {
    struct stat st {};
    if (::lstat(join_prefixed(root_prefix, std::string(b) + "/" + area + "/" + tid).c_str(), &st) == 0 &&
        S_ISDIR(st.st_mode)) {
      return true;
    }
  }
  return false;
}

bool title_runs_from_backup(const std::string &root_prefix, const std::string &tid) {
  const char *bases[] = {"/user", "/mnt/ext0/user", "/mnt/ext1/user"};
  for (const char *b : bases) {
    for (const char *lnk : {"/mount.lnk", "/mount_img.lnk"}) {
      struct stat st {};
      if (::lstat(join_prefixed(root_prefix, std::string(b) + "/app/" + tid + lnk).c_str(), &st) == 0) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool has_only_update_residue(const std::string &dir_path) {
  DIR *d = ::opendir(dir_path.c_str());
  if (!d) return false;
  bool any_residue = false;
  bool only_residue = true;
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) continue;
    if (is_update_residue_file(de->d_name)) {
      struct stat st {};
      const std::string full = dir_path + "/" + de->d_name;
      if (::lstat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        any_residue = true;
        continue;
      }
    }
    only_residue = false;
    break;
  }
  ::closedir(d);
  return any_residue && only_residue;
}

bool parse_pkg_header(const std::string &pkg_path,
                      std::string &out_title_id,
                      char &out_kind) {
  out_title_id.clear();
  out_kind = '\0';
  const int fd = ::open(pkg_path.c_str(), O_RDONLY | O_NOFOLLOW);
  if (fd < 0) return false;
  unsigned char hdr[0x100] {};
  const ssize_t n = ::read(fd, hdr, sizeof(hdr));
  ::close(fd);
  if (n < 0x40 + 36) return false;
  if (hdr[0] != 0x7F || hdr[1] != 'C' || hdr[2] != 'N' || hdr[3] != 'T') return false;
  const std::string content_id(reinterpret_cast<const char *>(hdr + 0x40), 36);
  const std::string tid = extract_embedded_title_id(content_id);
  if (tid.empty()) return false;
  out_title_id = tid;
  // PS4/PS5 PKG flags at 0x04..0x07 (big-endian uint32): content_type at 0x0C..0x0F
  const uint32_t content_type = (static_cast<uint32_t>(hdr[0x0C]) << 24) |
                                (static_cast<uint32_t>(hdr[0x0D]) << 16) |
                                (static_cast<uint32_t>(hdr[0x0E]) << 8) |
                                static_cast<uint32_t>(hdr[0x0F]);
  if (content_type == 0x1A) out_kind = 'b';       // GD (Game Data / Base)
  else if (content_type == 0x1B) out_kind = 'd';  // AC (Add-on Content)
  else if (content_type == 0x1C) out_kind = 'p';  // DP / Patch
  else if (content_type == 0x1E) out_kind = 'l';  // AL (License only)
  return true;
}

bool is_protected_jailbreak_title(const std::string &title_id) {
  static const char *const kProtected[] = {
      "PPSA01650",  // YouTube (Y2JB)
      "CUSA01015",  // YouTube PS4
      "PPSA01651",  // Netflix ('N Hack)
      "CUSA00127",  // Netflix PS4
      "CUSA00129",  // Netflix US
  };
  for (const char *id : kProtected) {
    if (title_id == id) return true;
  }
  return false;
}

std::vector<MountInfo> collect_mounts(const std::string &root_prefix) {
  std::vector<MountInfo> out;
  std::vector<std::string> candidates = {"/data", "/user", "/mnt/ext0", "/mnt/ext1"};
  for (int i = 0; i < 8; ++i) {
    candidates.push_back("/mnt/usb" + std::to_string(i));
  }
  for (const auto &virt : candidates) {
    struct statvfs sv {};
    const std::string real = join_prefixed(root_prefix, virt);
    if (::statvfs(real.c_str(), &sv) != 0 || sv.f_blocks == 0) continue;
    MountInfo m;
    m.path = virt;
    m.total_mb = (static_cast<uint64_t>(sv.f_blocks) * sv.f_frsize) / kMiB;
    m.free_mb = (static_cast<uint64_t>(sv.f_bavail) * sv.f_frsize) / kMiB;
    out.push_back(std::move(m));
  }
  return out;
}

TreeResult analyze_tree(const std::string &target_path,
                        size_t max_entries,
                        const std::string &root_prefix) {
  TreeResult res;
  if (!is_safe_virt_path(target_path)) {
    res.error = "Invalid path";
    return res;
  }
  const std::string real_root = join_prefixed(root_prefix, target_path);
  struct stat root_st {};
  if (::lstat(real_root.c_str(), &root_st) != 0 || !S_ISDIR(root_st.st_mode)) {
    res.error = "Directory not found";
    return res;
  }
  res.ok = true;
  res.root = target_path;

  DIR *d = ::opendir(real_root.c_str());
  if (!d) {
    res.ok = false;
    res.error = "Cannot open directory";
    return res;
  }

  std::unordered_set<InodeKey, InodeHash> seen_inodes;
  const uint64_t root_dev = static_cast<uint64_t>(root_st.st_dev);
  struct dirent *de = nullptr;
  while ((de = ::readdir(d)) != nullptr) {
    if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0) continue;
    const std::string child_virt = (target_path == "/" ? "" : target_path) + "/" + de->d_name;
    const std::string child_real = real_root + "/" + de->d_name;
    struct stat st {};
    if (::lstat(child_real.c_str(), &st) != 0) continue;
    if (static_cast<uint64_t>(st.st_dev) != root_dev) continue;
    if (S_ISLNK(st.st_mode)) continue;

    TreeEntry te;
    te.name = de->d_name;
    te.path = child_virt;
    if (S_ISDIR(st.st_mode)) {
      te.is_dir = true;
      WalkStats ws;
      walk_dir_same_dev(child_real, root_dev, seen_inodes, ws, 0);
      te.bytes = ws.bytes;
      te.files = ws.files;
      te.dirs = ws.dirs;
      res.total_dirs += 1 + ws.dirs;
      res.total_files += ws.files;
      res.total_bytes += ws.bytes;
    } else if (S_ISREG(st.st_mode)) {
      te.is_dir = false;
      WalkStats fws;
      if (!record_reg_file(st, seen_inodes, fws)) continue;
      te.bytes = fws.bytes;
      te.files = 1;
      res.total_files += 1;
      res.total_bytes += te.bytes;
    } else {
      continue;
    }
    res.children.push_back(std::move(te));
  }
  ::closedir(d);

  std::sort(res.children.begin(), res.children.end(),
            [](const TreeEntry &a, const TreeEntry &b) {
              if (a.bytes != b.bytes) return a.bytes > b.bytes;
              return a.name < b.name;
            });
  if (max_entries > 0 && res.children.size() > max_entries) {
    res.children.resize(max_entries);
  }
  return res;
}

std::vector<GameStorageInfo> analyze_games(const std::string &root_prefix) {
  std::map<std::string, GameStorageInfo> by_id;
  std::unordered_set<InodeKey, InodeHash> seen_inodes;

  auto add_part = [&](const std::string &tid, const std::string &cat, const std::string &virt_path) {
    if (!is_title_id(tid)) return int64_t{0};
    const WalkStats ws = measure_path_stats(join_prefixed(root_prefix, virt_path), seen_inodes);
    if (ws.bytes == 0 && ws.files == 0) return int64_t{0};
    GameStorageInfo &g = by_id[tid];
    g.title_id = tid;
    g.total_bytes += ws.bytes;
    g.parts.push_back(GamePart{cat, virt_path, ws.bytes, ws.files});
    return ws.max_mtime;
  };

  struct AreaSpec {
    const char *base_dir;
    const char *category;
  };
  const AreaSpec areas[] = {
      {"/user/app", "Game"},
      {"/mnt/ext0/user/app", "Game"},
      {"/mnt/ext1/user/app", "Game"},
      {"/user/patch", "Update"},
      {"/mnt/ext0/user/patch", "Update"},
      {"/mnt/ext1/user/patch", "Update"},
      {"/user/addcont", "Add-ons"},
      {"/mnt/ext0/user/addcont", "Add-ons"},
      {"/mnt/ext1/user/addcont", "Add-ons"},
      {"/user/download", "Downloads"},
      {"/user/appmeta", "Metadata"},
      {"/user/av_contents/photo", "Media"},
      {"/user/av_contents/video", "Media"},
  };
  for (const auto &a : areas) {
    DIR *d = ::opendir(join_prefixed(root_prefix, a.base_dir).c_str());
    if (!d) continue;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (de->d_name[0] == '.') continue;
      if (!is_title_id(de->d_name)) continue;
      const std::string tid = de->d_name;
      const std::string entry_virt = std::string(a.base_dir) + "/" + tid;
      if (std::strcmp(a.category, "Game") == 0 &&
          has_only_update_residue(join_prefixed(root_prefix, entry_virt))) {
        continue;
      }
      add_part(tid, a.category, entry_virt);

      if (std::strcmp(a.category, "Game") == 0) {
        for (const char *lnk : {"/mount.lnk", "/mount_img.lnk"}) {
          std::string target = read_small_text(join_prefixed(root_prefix, entry_virt + lnk), 1024);
          while (!target.empty() && (target.back() == '\n' || target.back() == '\r' || target.back() == ' ')) {
            target.pop_back();
          }
          if (!target.empty() && target[0] == '/' && is_safe_virt_path(target)) {
            add_part(tid, "External Dump", target);
          }
        }
      }
    }
    ::closedir(d);
  }

  // Savedata per user profile (/user/home/<uid>/savedata* and /user/home/<uid>/savedata_prospero)
  DIR *hd = ::opendir(join_prefixed(root_prefix, "/user/home").c_str());
  if (hd) {
    struct dirent *ude = nullptr;
    while ((ude = ::readdir(hd)) != nullptr) {
      if (ude->d_name[0] == '.') continue;
      const std::string ubase = std::string("/user/home/") + ude->d_name;
      for (const char *sdir : {"/savedata", "/savedata_prospero"}) {
        const std::string sroot = ubase + sdir;
        DIR *sd = ::opendir(join_prefixed(root_prefix, sroot).c_str());
        if (!sd) continue;
        struct dirent *sde = nullptr;
        while ((sde = ::readdir(sd)) != nullptr) {
          if (sde->d_name[0] == '.') continue;
          const std::string tid = extract_embedded_title_id(sde->d_name);
          if (!tid.empty()) {
            const std::string svirt = sroot + "/" + sde->d_name;
            const int64_t smtime = add_part(tid, "Saves", svirt);
            auto it = by_id.find(tid);
            if (it != by_id.end() && smtime > it->second.last_saved) {
              it->second.last_saved = smtime;
            }
          }
        }
        ::closedir(sd);
      }
    }
    ::closedir(hd);
  }

  std::vector<GameStorageInfo> out;
  for (auto &kv : by_id) {
    GameStorageInfo &g = kv.second;
    const bool only_meta = std::all_of(g.parts.begin(), g.parts.end(),
                                       [](const GamePart &p) { return p.category == "Metadata"; });
    if (only_meta) continue;
    g.name = read_game_title(root_prefix, g.title_id);
    g.icon_path = find_game_icon_virt(root_prefix, g.title_id);
    std::sort(g.parts.begin(), g.parts.end(),
              [](const GamePart &a, const GamePart &b) { return a.bytes > b.bytes; });
    out.push_back(std::move(g));
  }
  std::sort(out.begin(), out.end(), [](const GameStorageInfo &a, const GameStorageInfo &b) {
    if (a.total_bytes != b.total_bytes) return a.total_bytes > b.total_bytes;
    return a.title_id < b.title_id;
  });
  return out;
}

std::vector<CleanupCandidate> scan_cleanup(const std::string &root_prefix, std::time_t now_override) {
  std::vector<CleanupCandidate> out;
  std::set<std::string> seen_paths;
  const std::time_t now = now_override > 0 ? now_override : std::time(nullptr);
  const std::set<std::string> installed = collect_installed_titles(root_prefix);

  auto push_item = [&](CleanupCandidate item) {
    if (seen_paths.insert(item.path).second) {
      out.push_back(std::move(item));
    }
  };

  // 1. Safe MaxHEN & coredump directories
  const struct {
    const char *dir;
    const char *cat;
    const char *reason;
  } safe_dirs[] = {
      {"/data/MaxHEN/tmp", "temp", "MaxHEN temporary staging file"},
      {"/data/MaxHEN/crashes", "crash", "MaxHEN crash report"},
      {"/data/ps5-coredump-dumper/coredumps", "crash", "Core dump saved by coredump payload"},
  };
  for (const auto &sd : safe_dirs) {
    DIR *d = ::opendir(join_prefixed(root_prefix, sd.dir).c_str());
    if (!d) continue;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (de->d_name[0] == '.') continue;
      const std::string virt = std::string(sd.dir) + "/" + de->d_name;
      const std::string real = join_prefixed(root_prefix, virt);
      struct stat st {};
      if (::lstat(real.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) continue;
      if (S_ISREG(st.st_mode)) {
        push_item({virt, sd.cat, "safe", sd.reason, "", stat_disk_bytes(st), false, false});
      }
    }
    ::closedir(d);
  }

  // 2. Sony update-workspace residue inside /user/app/<TID> (from PS5-Cleanup rest_ordner.h)
  for_each_app_title(root_prefix, [&](const std::string &tid, const std::string &virt, const std::string &real, bool residue) {
    if (!residue) return;
    std::unordered_set<InodeKey, InodeHash> seen_inodes;
    const WalkStats ws = measure_path_stats(real, seen_inodes);
    push_item({virt, "update_residue", "safe",
               "Unregistered title folder containing only Sony update residue (delta.pkg/latest.pbm)",
               tid, ws.bytes, true, is_protected_jailbreak_title(tid)});
  });

  // 3. Orphaned patch / addcont / download / appmeta folders (Review tier)
  const struct {
    const char *dir;
    const char *reason;
  } orphan_roots[] = {
      {"/user/patch", "Update of a game that is not installed"},
      {"/user/addcont", "Add-ons of a game that is not installed"},
      {"/user/download", "Download data of a game that is not installed"},
      {"/user/appmeta", "Home screen metadata of a game that is not installed"},
      {"/mnt/ext0/user/patch", "Update on M.2 of a game that is not installed"},
      {"/mnt/ext0/user/addcont", "Add-ons on M.2 of a game that is not installed"},
      {"/mnt/ext1/user/patch", "Update on M.2 of a game that is not installed"},
      {"/mnt/ext1/user/addcont", "Add-ons on M.2 of a game that is not installed"},
      {"/mnt/ext1/user/download", "Download data on M.2 of a game that is not installed"},
      {"/mnt/ext1/user/appmeta", "Home screen metadata on M.2 of a game that is not installed"},
  };
  for (const auto &oroot : orphan_roots) {
    DIR *d = ::opendir(join_prefixed(root_prefix, oroot.dir).c_str());
    if (!d) continue;
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (de->d_name[0] == '.') continue;
      if (!is_title_id(de->d_name)) continue;
      const std::string tid = de->d_name;
      if (installed.count(tid)) continue;
      const bool prot = is_protected_jailbreak_title(tid);
      const std::string virt = std::string(oroot.dir) + "/" + tid;
      std::unordered_set<InodeKey, InodeHash> seen_inodes;
      const WalkStats ws = measure_path_stats(join_prefixed(root_prefix, virt), seen_inodes);
      if (ws.bytes == 0 && ws.files == 0) continue;
      push_item({virt, "orphan_dir", "review",
                 prot ? "Protected jailbreak-related title folder (do not auto-delete)" : oroot.reason,
                 tid, ws.bytes, true, prot});
    }
    ::closedir(d);
  }

  // 4. Scan common file drop roots for PKGs, PUPs, crash dumps, partial transfers, and big logs
  std::vector<std::string> file_scan_roots = {
      "/data", "/data/pkg", "/user/download", "/mnt/ext0", "/mnt/ext1",
  };
  for (int i = 0; i < 8; ++i) {
    file_scan_roots.push_back("/mnt/usb" + std::to_string(i));
  }

  for (const auto &scan_root : file_scan_roots) {
    const std::string real_dir = join_prefixed(root_prefix, scan_root);
    DIR *d = ::opendir(real_dir.c_str());
    if (!d) continue;
    const bool is_internal = !starts_with(scan_root, "/mnt/");
    struct dirent *de = nullptr;
    while ((de = ::readdir(d)) != nullptr) {
      if (de->d_name[0] == '.') continue;
      const std::string fname = de->d_name;
      const std::string lname = to_lower(fname);
      const std::string virt = scan_root + "/" + fname;
      const std::string real = real_dir + "/" + fname;
      struct stat st {};
      if (::lstat(real.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) continue;
      const uint64_t bytes = stat_disk_bytes(st);
      const std::time_t age = now >= st.st_mtime ? (now - st.st_mtime) : 0;

      if (ends_with(lname, ".prosperodmp")) {
        push_item({virt, "crash", "safe", "PS5 crash dump (.prosperodmp)", "", bytes, false, false});
        continue;
      }

      if (ends_with(lname, ".pup") && scan_root.find("/homebrew") == std::string::npos) {
        push_item({virt, "pup", "review", "System software update (.pup) file", "", bytes, false, false});
        continue;
      }

      if (ends_with(lname, ".ava-part") && bytes >= kMinPartBytes && age >= kWeekSec) {
        push_item({virt, "partial", "safe", "Unfinished ps5upload transfer (>7 days old)", "", bytes, false, false});
        continue;
      }

      bool is_part = false;
      for (const char *tail : {".pkg.part", ".part", ".ferry-part", ".crdownload"}) {
        if (ends_with(lname, tail)) { is_part = true; break; }
      }
      if (is_part && bytes >= kMinPartBytes && age >= kHourSec) {
        push_item({virt, "partial", "safe", "Unfinished transfer (>1 hour untouched)", "", bytes, false, false});
        continue;
      }

      if (ends_with(lname, ".partial") && bytes >= kMinPartBytes && age >= kHourSec) {
        struct stat jst {};
        if (::lstat((real + ".json").c_str(), &jst) != 0) {
          push_item({virt, "partial", "review", "Unfinished download (.partial without .json resume file)", "", bytes, false, false});
        }
        continue;
      }

      if (ends_with(lname, ".tmp") && bytes >= kMinPartBytes && age >= kHourSec) {
        push_item({virt, "temp", "review", "Temporary file (>1 hour untouched)", "", bytes, false, false});
        continue;
      }

      const std::string log_base = normalize_log_base(lname);
      if (ends_with(log_base, ".log") && bytes >= kMinLogBytes && !is_numeric_db_log(log_base)) {
        if (age >= kHourSec) {
          push_item({virt, "log", "safe", "Large log file (>1 MB, untouched >1h)", "", bytes, false, false});
        } else {
          push_item({virt, "log", "review", "Active log file written in the last hour", "", bytes, false, false});
        }
        continue;
      }

      if (ends_with(lname, ".pkg")) {
        std::string pkg_tid;
        char pkg_kind = '\0';
        const bool parsed = parse_pkg_header(real, pkg_tid, pkg_kind);
        if (pkg_tid.empty()) pkg_tid = extract_embedded_title_id(fname);
        if (pkg_tid.empty() || pkg_kind == 'l') continue;
        if (installed.count(pkg_tid)) {
          if (title_runs_from_backup(root_prefix, pkg_tid)) {
            push_item({virt, "pkg_external", "review",
                       "Installer for title running via mount.lnk backup — verify before deleting",
                       pkg_tid, bytes, false, false});
          } else if (pkg_kind == 'p' && !title_has_subarea(root_prefix, "patch", pkg_tid)) {
            push_item({virt, "pkg_external", "review",
                       "Patch PKG for installed title (no patch folder installed yet)",
                       pkg_tid, bytes, false, false});
          } else if (pkg_kind == 'd' && !title_has_subarea(root_prefix, "addcont", pkg_tid)) {
            push_item({virt, "pkg_external", "review",
                       "DLC PKG for installed title (no addcont folder installed yet)",
                       pkg_tid, bytes, false, false});
          } else if (is_internal && parsed && age >= kHourSec) {
            push_item({virt, "pkg_installed", "safe",
                       "Installer PKG on internal storage for an already-installed title",
                       pkg_tid, bytes, false, false});
          } else {
            push_item({virt, "pkg_external", "review",
                       is_internal ? "Recently modified PKG for installed title" : "PKG on external USB/M.2 for installed title",
                       pkg_tid, bytes, false, false});
          }
        }
      }
    }
    ::closedir(d);
  }

  std::sort(out.begin(), out.end(), [](const CleanupCandidate &a, const CleanupCandidate &b) {
    if (a.tier != b.tier) return a.tier == "safe";
    if (a.bytes != b.bytes) return a.bytes > b.bytes;
    return a.path < b.path;
  });
  return out;
}

CleanSelectedResult clean_selected(const std::vector<std::string> &paths,
                                   bool dry_run,
                                   const std::string &root_prefix) {
  CleanSelectedResult res;
  res.dry_run = dry_run;
  for (const auto &virt : paths) {
    if (!is_safe_virt_path(virt) || !is_safe_cleanup_root(virt)) {
      ++res.skipped;
      res.skipped_paths.push_back(virt);
      continue;
    }
    const std::string real = join_prefixed(root_prefix, virt);
    struct stat st {};
    if (::lstat(real.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) {
      ++res.skipped;
      res.skipped_paths.push_back(virt);
      continue;
    }
    std::unordered_set<InodeKey, InodeHash> seen_inodes;
    const WalkStats ws = measure_path_stats(real, seen_inodes);
    if (dry_run) {
      ++res.removed;
      res.freed_bytes += ws.bytes;
      res.removed_paths.push_back(virt);
      continue;
    }
    bool ok = false;
    if (S_ISDIR(st.st_mode)) {
      ok = rm_tree_same_dev(real, static_cast<uint64_t>(st.st_dev), 0);
    } else if (S_ISREG(st.st_mode)) {
      ok = (::unlink(real.c_str()) == 0);
    }
    if (ok) {
      ++res.removed;
      res.freed_bytes += ws.bytes;
      res.removed_paths.push_back(virt);
    } else {
      ++res.skipped;
      res.skipped_paths.push_back(virt);
    }
  }
  return res;
}

}  // namespace storage_analyzer
