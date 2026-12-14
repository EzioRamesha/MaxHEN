#include "sprx_plugin_manager_runtime.hpp"

#include "daemon_ops.hpp"
#include "target_patch_runtime.hpp"

#include <max/log.h>
#include <max/proc_query.h>
#include <max/pt.h>
#include <max/sprx_plugin_manager.hpp>

#include <max/kernel_sdk.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" {
#include "sha256.h"
}

namespace max::daemon::sprx_plugins {
namespace {

class CurrentGameTarget final : public max::sprx::ISprxTargetProvider {
public:
  bool current(max::sprx::SprxTarget *out) noexcept override {
    if (!out)
      return false;
    std::string title_id;
    int app_id = -1;
    const int pid = get_game_pid();
    if (pid <= 1 || !get_running_app_tid(title_id, app_id))
      return false;
    out->pid = static_cast<pid_t>(pid);
    out->title_id = std::move(title_id);
    return true;
  }
};

constexpr char kLoadStartModuleNid[] = "wzvqT4UqKX8";
constexpr char kPthreadCreateNid[] = "OxhIB8LB-PQ";
constexpr uint32_t kBigAppReadyPollMs = 100;
constexpr uint32_t kBigAppRegisterWaitMs = 2000;
constexpr const char *kSandboxRoot = "/mnt/sandbox";
constexpr const char *kStageSubdir = ".max_sprx";

bool is_directory(const std::string &path) noexcept {
  struct stat st {};
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool is_regular_file(const std::string &path) noexcept {
  struct stat st {};
  return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool find_sandbox_slot(std::string_view title_id, std::string *slot_out) {
  if (!slot_out || title_id.empty())
    return false;

  std::string best_slot;
  time_t best_mtime = 0;
  for (int slot = 0; slot <= 50; ++slot) {
    char buf[128] = {};
    std::snprintf(buf, sizeof(buf), "%s/%.*s_%03d", kSandboxRoot,
                  static_cast<int>(title_id.size()), title_id.data(), slot);
    struct stat st {};
    if (stat(buf, &st) == 0 && S_ISDIR(st.st_mode)) {
      if (best_slot.empty() || st.st_mtime >= best_mtime) {
        best_slot = buf;
        best_mtime = st.st_mtime;
      }
    }
  }
  if (best_slot.empty())
    return false;
  *slot_out = std::move(best_slot);
  return true;
}

bool find_sandbox_stage_dir(const std::string &slot_path,
                            std::string *host_dir_out,
                            std::string *guest_dir_out) {
  if (!host_dir_out || !guest_dir_out || slot_path.empty())
    return false;

  /* Prefer exec-capable mounts inside the sandbox; avoid download0 (noexec). */
  constexpr const char *kSubdirs[] = {"data", "system_tmp", "temp0"};
  for (const char *sub : kSubdirs) {
    const std::string candidate = slot_path + "/" + sub;
    if (is_directory(candidate)) {
      *host_dir_out = candidate + "/" + kStageSubdir;
      *guest_dir_out = std::string("/") + sub + "/" + kStageSubdir;
      return true;
    }
  }

  *host_dir_out = slot_path + "/" + kStageSubdir;
  *guest_dir_out = std::string("/") + kStageSubdir;
  return true;
}

constexpr uint32_t kOrbisMagic = 0x1D3D154Fu;
constexpr uint32_t kSceDynlibData = 0x61000000u;
constexpr uint32_t kSceRelro = 0x61000010u;
constexpr uint32_t kSceComment = 0x6FFFFF00u;
constexpr uint32_t kSceVersion = 0x6FFFFF01u;
constexpr uint16_t kSceDynamic = 0xFE18u;
constexpr uint64_t kPropSigned = 1ull << 2;
constexpr uint64_t kPropBlocks = 1ull << 11;
constexpr unsigned kPropBlockShift = 12;
constexpr uint64_t kPropDigests = 1ull << 16;
constexpr unsigned kPropIndexShift = 20;
constexpr uint64_t kBlockBits = 2;
constexpr size_t kBlockSize = 0x4000;
constexpr size_t kDigestSize = 0x20;
constexpr size_t kMetaBlockSize = 80;
constexpr size_t kMetaFooterFlag = 48;
constexpr size_t kSignatureSize = 0x100;
constexpr size_t kMaxSelfImage = 0x10000000;
constexpr uint64_t kFakeAuthId = 0x3100000000000002ull;
constexpr uint64_t kFakeType = 1;
constexpr uint64_t kFakeVersion = 0x03500000ull;
constexpr uint16_t kNpdrmBlock = 3;

struct FselfHeader {
  uint32_t magic;
  uint8_t version;
  uint8_t mode;
  uint8_t endian;
  uint8_t attributes;
  uint32_t key_type;
  uint16_t header_size;
  uint16_t metadata_size;
  uint64_t file_size;
  uint16_t segment_count;
  uint16_t flags;
  uint8_t pad[4];
};

struct FselfSegment {
  uint64_t flags;
  uint64_t offset;
  uint64_t compressed_size;
  uint64_t uncompressed_size;
};

struct FselfExInfo {
  uint64_t authid;
  uint64_t type;
  uint64_t app_version;
  uint64_t fw_version;
  uint8_t digest[kDigestSize];
};

struct FselfNpdrmBlock {
  uint16_t type;
  uint8_t pad[14];
  uint8_t content_id[19];
  uint8_t random_pad[13];
};

static_assert(sizeof(FselfHeader) == 0x20 && sizeof(FselfSegment) == 0x20 &&
                  sizeof(FselfExInfo) == 0x40 &&
                  sizeof(FselfNpdrmBlock) == 0x30,
              "FSELF struct layout mismatch");

size_t align16(size_t value) { return (value + 15) & ~static_cast<size_t>(15); }

bool in_range(uint64_t offset, uint64_t length, size_t size) {
  return offset <= size && length <= size - offset;
}

bool read_elf_headers(const uint8_t *data, size_t size, Elf64_Ehdr &ehdr,
                      std::vector<Elf64_Phdr> &phdrs) {
  if (!data || !in_range(0, sizeof(ehdr), size))
    return false;
  std::memcpy(&ehdr, data, sizeof(ehdr));
  if (std::memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
      ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
      ehdr.e_phentsize != sizeof(Elf64_Phdr) ||
      ehdr.e_phoff < sizeof(Elf64_Ehdr) ||
      !in_range(ehdr.e_phoff, ehdr.e_phnum * sizeof(Elf64_Phdr), size))
    return false;
  phdrs.resize(ehdr.e_phnum);
  if (ehdr.e_phnum)
    std::memcpy(phdrs.data(), data + ehdr.e_phoff,
                phdrs.size() * sizeof(Elf64_Phdr));
  return true;
}

bool elf_is_module(const uint8_t *data, size_t size) {
  Elf64_Ehdr ehdr{};
  std::vector<Elf64_Phdr> phdrs;
  if (!read_elf_headers(data, size, ehdr, phdrs))
    return false;
  if (ehdr.e_type == kSceDynamic)
    return true;
  for (const Elf64_Phdr &phdr : phdrs) {
    if (phdr.p_type == kSceDynlibData)
      return true;
  }
  return false;
}

bool elf_to_fself(const uint8_t *data, size_t size,
                  std::vector<uint8_t> &self) {
  Elf64_Ehdr ehdr{};
  std::vector<Elf64_Phdr> phdrs;
  self.clear();
  if (size > kMaxSelfImage || !read_elf_headers(data, size, ehdr, phdrs))
    return false;

  std::vector<size_t> signed_segments;
  const Elf64_Phdr *version = nullptr;
  for (size_t i = 0; i < phdrs.size(); ++i) {
    const Elf64_Phdr &phdr = phdrs[i];
    if (!in_range(phdr.p_offset, phdr.p_filesz, size))
      return false;
    if (phdr.p_type == kSceVersion && phdr.p_filesz)
      version = &phdr;
    if (phdr.p_type == PT_LOAD || phdr.p_type == kSceRelro ||
        phdr.p_type == kSceDynlibData || phdr.p_type == kSceComment)
      signed_segments.push_back(i);
  }

  const size_t count = signed_segments.size() * 2;
  const size_t elf_header = align16(std::max<size_t>(
      ehdr.e_ehsize, ehdr.e_phoff + phdrs.size() * sizeof(Elf64_Phdr)));
  const size_t elf_at = sizeof(FselfHeader) + count * sizeof(FselfSegment);
  const size_t header_size =
      elf_at + elf_header + sizeof(FselfExInfo) + sizeof(FselfNpdrmBlock);
  const size_t meta_size =
      count * kMetaBlockSize + kMetaBlockSize + kSignatureSize;
  if (header_size > UINT16_MAX || meta_size > UINT16_MAX)
    return false;

  std::vector<FselfSegment> entries(count);
  size_t offset = header_size + meta_size;
  for (size_t k = 0; k < signed_segments.size(); ++k) {
    const Elf64_Phdr &phdr = phdrs[signed_segments[k]];
    FselfSegment &meta = entries[k * 2];
    FselfSegment &body = entries[k * 2 + 1];
    const size_t digests =
        (phdr.p_filesz + kBlockSize - 1) / kBlockSize * kDigestSize;
    meta.flags = kPropSigned | kPropDigests |
                 (static_cast<uint64_t>(k * 2 + 1) << kPropIndexShift);
    meta.offset = offset;
    meta.compressed_size = meta.uncompressed_size = digests;
    offset = align16(offset + digests);

    body.flags = kPropSigned | kPropBlocks | (kBlockBits << kPropBlockShift) |
                 (static_cast<uint64_t>(signed_segments[k]) << kPropIndexShift);
    body.offset = offset;
    body.compressed_size = body.uncompressed_size = phdr.p_filesz;
    offset = align16(offset + phdr.p_filesz);
  }

  const size_t file_size = offset;
  self.assign(file_size + (version ? version->p_filesz : 0), 0);

  FselfHeader head{};
  head.magic = kOrbisMagic;
  head.mode = 1;
  head.endian = 1;
  head.attributes = 0x12;
  head.key_type = 0x101;
  head.header_size = static_cast<uint16_t>(header_size);
  head.metadata_size = static_cast<uint16_t>(meta_size);
  head.file_size = file_size;
  head.segment_count = static_cast<uint16_t>(count);
  head.flags = 0x22;

  uint8_t *out = self.data();
  std::memcpy(out, &head, sizeof(head));
  if (count)
    std::memcpy(out + sizeof(head), entries.data(),
                count * sizeof(FselfSegment));

  Elf64_Ehdr stripped = ehdr;
  stripped.e_shnum = 0;
  std::memcpy(out + elf_at, &stripped, sizeof(stripped));
  if (!phdrs.empty())
    std::memcpy(out + elf_at + ehdr.e_phoff, phdrs.data(),
                phdrs.size() * sizeof(Elf64_Phdr));

  FselfExInfo info{};
  info.authid = kFakeAuthId;
  info.type = kFakeType;
  info.app_version = kFakeVersion;
  info.fw_version = kFakeVersion;
  SHA256_CTX ctx{};
  sha256_init(&ctx);
  sha256_update(&ctx, data, size);
  sha256_final(&ctx, info.digest);
  std::memcpy(out + elf_at + elf_header, &info, sizeof(info));

  FselfNpdrmBlock npdrm{};
  npdrm.type = kNpdrmBlock;
  std::memcpy(out + elf_at + elf_header + sizeof(info), &npdrm, sizeof(npdrm));

  const uint32_t footer_flag = 0x10000;
  std::memcpy(out + header_size + count * kMetaBlockSize + kMetaFooterFlag,
              &footer_flag, sizeof(footer_flag));

  for (size_t k = 0; k < signed_segments.size(); ++k) {
    const Elf64_Phdr &phdr = phdrs[signed_segments[k]];
    if (phdr.p_filesz)
      std::memcpy(out + entries[k * 2 + 1].offset, data + phdr.p_offset,
                  phdr.p_filesz);
  }
  if (version)
    std::memcpy(out + file_size, data + version->p_offset, version->p_filesz);
  return true;
}

bool is_unsigned_elf_file(const std::string &path) noexcept {
  const int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return false;
  uint8_t magic[4]{};
  const ssize_t n = read(fd, magic, sizeof(magic));
  close(fd);
  return n == 4 && std::memcmp(magic, ELFMAG, SELFMAG) == 0;
}

bool write_all_fd(int fd, const uint8_t *buf, size_t len) noexcept {
  size_t written = 0;
  while (written < len) {
    const ssize_t w = write(fd, buf + written, len - written);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    written += static_cast<size_t>(w);
  }
  return true;
}

bool copy_file_for_sandbox(const std::string &src_path,
                           const std::string &dst_dir,
                           const std::string &dst_path) noexcept {
  if (mkdir(dst_dir.c_str(), 0755) != 0 && errno != EEXIST)
    return false;
  (void)chmod(dst_dir.c_str(), 0755);

  const int src_fd = open(src_path.c_str(), O_RDONLY);
  if (src_fd < 0)
    return false;

  struct stat st {};
  std::vector<uint8_t> raw;
  std::vector<uint8_t> wrapped;
  bool use_wrapped = false;
  if (fstat(src_fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 &&
      static_cast<size_t>(st.st_size) <= kMaxSelfImage) {
    uint8_t hdr[4]{};
    const ssize_t h = pread(src_fd, hdr, sizeof(hdr), 0);
    if (h == 4 && std::memcmp(hdr, ELFMAG, SELFMAG) == 0) {
      raw.resize(static_cast<size_t>(st.st_size));
      size_t got = 0;
      while (got < raw.size()) {
        const ssize_t n = read(src_fd, raw.data() + got, raw.size() - got);
        if (n < 0) {
          if (errno == EINTR)
            continue;
          raw.clear();
          break;
        }
        if (n == 0)
          break;
        got += static_cast<size_t>(n);
      }
      if (got == raw.size() && elf_is_module(raw.data(), raw.size()) &&
          elf_to_fself(raw.data(), raw.size(), wrapped)) {
        use_wrapped = true;
        LOG_INFO("[sprx-manager] signed unsigned module %s as fake SELF (%zu bytes)",
                 src_path.c_str(), wrapped.size());
      }
    }
  }

  const std::string tmp_path = dst_path + ".tmp";
  const int dst_fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0755);
  if (dst_fd < 0) {
    close(src_fd);
    return false;
  }

  bool ok = true;
  if (use_wrapped) {
    ok = write_all_fd(dst_fd, wrapped.data(), wrapped.size());
  } else {
    if (lseek(src_fd, 0, SEEK_SET) < 0)
      ok = false;
    uint8_t buf[16384];
    while (ok) {
      const ssize_t n = read(src_fd, buf, sizeof(buf));
      if (n == 0)
        break;
      if (n < 0) {
        if (errno == EINTR)
          continue;
        ok = false;
        break;
      }
      ok = write_all_fd(dst_fd, buf, static_cast<size_t>(n));
    }
  }

  if (close(dst_fd) != 0)
    ok = false;
  close(src_fd);

  if (!ok) {
    (void)unlink(tmp_path.c_str());
    return false;
  }
  (void)chmod(tmp_path.c_str(), 0755);
  if (rename(tmp_path.c_str(), dst_path.c_str()) != 0) {
    (void)unlink(tmp_path.c_str());
    return false;
  }
  (void)chmod(dst_path.c_str(), 0755);
  return true;
}

bool read_ucred_snapshot(pid_t pid,
                         max::target::TargetCredSnapshot &snap) noexcept {
  if (pid <= 1 || kernel_get_proc(pid) == 0)
    return false;
  snap = {};
  snap.uid = kernel_get_ucred_uid(pid);
  snap.ruid = kernel_get_ucred_ruid(pid);
  snap.svuid = kernel_get_ucred_svuid(pid);
  snap.rgid = kernel_get_ucred_rgid(pid);
  snap.svgid = kernel_get_ucred_svgid(pid);
  snap.authid = kernel_get_ucred_authid(pid);
#if defined(__ORBIS__) || defined(PS4)
  {
    const intptr_t ucred = kernel_get_proc_ucred(pid);
    if (!ucred || kernel_copyout(ucred + 0x80, snap.attrs, sizeof(snap.attrs)) != 0)
      return false;
  }
  return snap.authid != 0 && kernel_get_ucred_caps(pid, snap.caps) == 0;
#else
  return snap.authid != 0 && kernel_get_ucred_caps(pid, snap.caps) == 0 &&
         kernel_get_ucred_attrs(pid, snap.attrs) == 0;
#endif
}

bool write_ucred_snapshot(
    pid_t pid, const max::target::TargetCredSnapshot &snap) noexcept {
  if (pid <= 1 || kernel_get_proc(pid) == 0)
    return false;
  bool ok = true;
#if defined(__ORBIS__) || defined(PS4)
  {
    const intptr_t ucred = kernel_get_proc_ucred(pid);
    if (!ucred || kernel_copyin(snap.attrs, ucred + 0x80, sizeof(snap.attrs)) != 0) {
      LOG_ERROR("[sprx-manager] restore attrs failed pid=%d",
                static_cast<int>(pid));
      ok = false;
    }
  }
#else
  if (kernel_set_ucred_attrs(pid, snap.attrs) != 0) {
    LOG_ERROR("[sprx-manager] restore attrs failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
#endif
  if (kernel_set_ucred_caps(pid, snap.caps) != 0) {
    LOG_ERROR("[sprx-manager] restore caps failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
  if (kernel_set_ucred_authid(pid, snap.authid) != 0) {
    LOG_ERROR("[sprx-manager] restore authid failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
  if (kernel_set_ucred_svgid(pid, snap.svgid) != 0) {
    LOG_ERROR("[sprx-manager] restore svgid failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
  if (kernel_set_ucred_rgid(pid, snap.rgid) != 0) {
    LOG_ERROR("[sprx-manager] restore rgid failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
  if (kernel_set_ucred_svuid(pid, snap.svuid) != 0) {
    LOG_ERROR("[sprx-manager] restore svuid failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
  if (kernel_set_ucred_ruid(pid, snap.ruid) != 0) {
    LOG_ERROR("[sprx-manager] restore ruid failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
  if (kernel_set_ucred_uid(pid, snap.uid) != 0) {
    LOG_ERROR("[sprx-manager] restore uid failed pid=%d",
              static_cast<int>(pid));
    ok = false;
  }
  return ok;
}

class PreparedTargetAccess final : public max::sprx::ITargetAccessPolicy {
public:
  max::sprx::AccessResult prepare(pid_t pid,
                                     std::string_view title_id) noexcept override {
    return prepare_for_module(pid, title_id, {});
  }

  max::sprx::AccessResult
  prepare_for_module(pid_t pid, std::string_view title_id,
                     std::string_view host_path) noexcept override {
    if (guard_ || active_pid_ != -1) {
      LOG_ERROR("[sprx-manager] active target lease still pending pid=%d",
                static_cast<int>(active_pid_));
      return {max::sprx::AccessStatus::PrepareFailed, {}};
    }

    auto guard =
        max::daemon::target_runtime::cred_manager().acquire_exclusive_target(
            pid);
    if (!guard)
      return {max::sprx::AccessStatus::PrepareFailed, {}};

    const intptr_t root_vnode = kernel_get_root_vnode();
    if (root_vnode == 0) {
      LOG_ERROR("[sprx-manager] kernel_get_root_vnode()=0 pid=%d",
                static_cast<int>(pid));
      return {max::sprx::AccessStatus::PrepareFailed, {}};
    }

    const intptr_t rootdir = kernel_get_proc_rootdir(pid);
    if (rootdir == 0) {
      LOG_ERROR("[sprx-manager] kernel_get_proc_rootdir()=0 pid=%d",
                static_cast<int>(pid));
      return {max::sprx::AccessStatus::PrepareFailed, {}};
    }

    const bool sandboxed = (rootdir != root_vnode);
    std::string target_path;
    if (sandboxed && !host_path.empty()) {
      /*
       * NEVER swap fd_rdir/fd_jdir on a live sandboxed game: while detached for
       * the loader thread, concurrent game threads opening /app0/... fail with
       * ENOENT and crash the game.
       *
       * If the exact host_path is already mounted inside the game's sandbox
       * (e.g. /mnt/sandbox/<TID>_000/data/... -> /data/...), pass it directly
       * with zero copy and no noexec mount issues.  Otherwise stage into an
       * exec-capable directory inside the sandbox (never download0, which is
       * mounted MNT_NOEXEC and causes EACCES / 0x8002000d).
       */
      std::string slot_path;
      if (!find_sandbox_slot(title_id, &slot_path)) {
        LOG_ERROR("[sprx-manager] sandbox directory not found pid=%d tid=%.*s",
                  static_cast<int>(pid), static_cast<int>(title_id.size()),
                  title_id.data());
        return {max::sprx::AccessStatus::PrepareFailed, {}};
      }

      const std::string direct_in_sandbox = slot_path + std::string(host_path);
      if (is_regular_file(direct_in_sandbox) &&
          !is_unsigned_elf_file(direct_in_sandbox)) {
        target_path.assign(host_path.data(), host_path.size());
        LOG_DEBUG("[sprx-manager] module directly visible in sandbox pid=%d path=%s",
                  static_cast<int>(pid), target_path.c_str());
      } else {
        std::string host_stage_dir;
        std::string guest_stage_dir;
        if (!find_sandbox_stage_dir(slot_path, &host_stage_dir, &guest_stage_dir)) {
          LOG_ERROR("[sprx-manager] no stage dir in sandbox pid=%d slot=%s",
                    static_cast<int>(pid), slot_path.c_str());
          return {max::sprx::AccessStatus::PrepareFailed, {}};
        }
        const size_t slash = host_path.find_last_of('/');
        const std::string_view base =
            slash == std::string_view::npos ? host_path
                                            : host_path.substr(slash + 1);
        const std::string host_stage_path =
            host_stage_dir + "/" + std::string(base);
        if (!copy_file_for_sandbox(std::string(host_path), host_stage_dir,
                                   host_stage_path)) {
          LOG_ERROR("[sprx-manager] failed to stage %.*s into %s errno=%d",
                    static_cast<int>(host_path.size()), host_path.data(),
                    host_stage_path.c_str(), errno);
          return {max::sprx::AccessStatus::PrepareFailed, {}};
        }
        target_path = guest_stage_dir + "/" + std::string(base);
        LOG_DEBUG("[sprx-manager] staged module for pid=%d host=%s guest=%s",
                  static_cast<int>(pid), host_stage_path.c_str(),
                  target_path.c_str());
      }
    }

    if (!max::daemon::target_runtime::cred_manager()
             .acquire_transient_elevation_locked(pid)) {
      LOG_ERROR("[sprx-manager] failed to acquire target elevation lease pid=%d tid=%.*s",
                static_cast<int>(pid), static_cast<int>(title_id.size()),
                title_id.data());
      return {max::sprx::AccessStatus::PrepareFailed, {}};
    }

    guard_ = std::move(guard);
    active_pid_ = pid;
    return {max::sprx::AccessStatus::Allowed, std::move(target_path)};
  }

  max::sprx::AccessResult restore(pid_t pid,
                                     std::string_view title_id) noexcept override {
    if (!guard_ || active_pid_ != pid) {
      LOG_WARN("[sprx-manager] restore called without matching target lease pid=%d",
               static_cast<int>(pid));
      return {max::sprx::AccessStatus::RestoreFailed, {}};
    }

    auto guard = std::move(guard_);
    active_pid_ = -1;
    if (!max::daemon::target_runtime::cred_manager()
             .release_transient_elevation_locked(pid)) {
      LOG_ERROR("[sprx-manager] target lease restore failed pid=%d tid=%.*s",
                static_cast<int>(pid), static_cast<int>(title_id.size()),
                title_id.data());
      return {max::sprx::AccessStatus::RestoreFailed, {}};
    }
    (void)guard;
    return {max::sprx::AccessStatus::Allowed, {}};
  }

private:
  max::target::TargetCredManager::ExclusiveTargetGuard guard_{};
  pid_t active_pid_ = -1;
};

struct Runtime {
  std::mutex mutex;
  max::sprx::PtraceSprxRuntime transport;
  PreparedTargetAccess access;
  CurrentGameTarget target;
  max::sprx::SprxPluginManager manager;

  Runtime() : manager(transport, access, target) {
    manager.set_scan_directory(kSprxDir);
  }
};

Runtime &runtime() {
  static Runtime value;
  return value;
}

void log_report(const char *operation,
                const max::sprx::SprxStartupReport &report) {
  for (const auto &issue : report.issues)
    LOG_WARN("[sprx-manager] line=%zu plugin=%s: %s", issue.line,
             issue.plugin_id.empty() ? "-" : issue.plugin_id.c_str(),
             issue.message.c_str());
  size_t loaded = 0;
  size_t failed = 0;
  size_t skipped = 0;
  for (const auto &item : report.results) {
    if (item.skipped_dependency)
      ++skipped;
    else if (item.load.succeeded())
      ++loaded;
    else {
      ++failed;
      const std::string detail = max::sprx::format_load_error(item.load);
      LOG_WARN("[sprx-manager] %s plugin=%s failed: %s (pid=%d remote=0x%08x)",
               operation, item.id.c_str(), detail.c_str(),
               static_cast<int>(item.load.pid),
               static_cast<unsigned int>(
                   static_cast<uint32_t>(item.load.remote_result)));
    }
  }
  LOG_INFO("[sprx-manager] %s catalog=%d entries=%zu loaded=%zu failed=%zu skipped=%zu",
           operation, report.catalog_loaded ? 1 : 0, report.results.size(),
           loaded, failed, skipped);
}

void run(const char *operation, bool reload) {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  if (reload) {
    std::vector<max::sprx::SprxCatalogIssue> issues;
    if (!current.manager.load_catalog(kCatalogPath, &issues)) {
      for (const auto &issue : issues)
        LOG_WARN("[sprx-manager] line=%zu: %s", issue.line, issue.message.c_str());
      return;
    }
  }
  const auto report = reload ? current.manager.start() : current.manager.reconcile();
  log_report(operation, report);
}

max::sprx::LifecycleTargetCheck check_lifecycle_target(
    Runtime &current, pid_t pid, std::string_view title_id,
    max::sprx::SprxTarget *observed_out = nullptr) {
  max::sprx::SprxTarget target;
  const bool has_current = current.target.current(&target);
  if (observed_out != nullptr && has_current)
    *observed_out = target;
  return max::sprx::classify_lifecycle_target(
      pid, title_id, max_proc_is_alive(pid), has_current, target);
}

} // namespace

void start() { run("startup", true); }
void reconcile() { run("reconcile", false); }

std::vector<max::sprx::SprxInventoryEntry> inventory() {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  return current.manager.inventory();
}

max::sprx::SprxOperationResult reload_catalog() {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  std::vector<max::sprx::SprxCatalogIssue> issues;
  const auto result = current.manager.reload_catalog(&issues);
  for (const auto &issue : issues)
    LOG_WARN("[sprx-manager] line=%zu plugin=%s: %s", issue.line,
             issue.plugin_id.empty() ? "-" : issue.plugin_id.c_str(),
             issue.message.c_str());
  return result;
}

max::sprx::SprxOperationResult load_now(std::string_view id) {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  return current.manager.load_now(id);
}

max::sprx::SprxOperationResult set_enabled(std::string_view id,
                                             bool enabled) {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  return current.manager.set_enabled(id, enabled);
}

max::sprx::SprxOperationResult set_auto_start(std::string_view id,
                                                bool auto_start) {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  return current.manager.set_auto_start(id, auto_start);
}

max::sprx::SprxOperationResult bind_target(
    std::string_view id, max::sprx::SprxTargetScope scope) {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  return current.manager.bind_target(id, scope);
}

max::sprx::SprxOperationResult remove(std::string_view id) {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  return current.manager.remove(id);
}

bool has_auto_start_for(pid_t pid, std::string_view title_id) {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  max::sprx::SprxTarget observed;
  const auto pre_check =
      check_lifecycle_target(current, pid, title_id, &observed);
  if (pre_check == max::sprx::LifecycleTargetCheck::Dead ||
      pre_check == max::sprx::LifecycleTargetCheck::Superseded) {
    return false;
  }
  (void)current.manager.reload_catalog();
  const auto catalog = current.manager.catalog();
  return !catalog.startup_order(title_id).empty();
}

bool are_nids_ready(pid_t pid) {
  if (pid <= 1 || !max_proc_is_alive(pid))
    return false;
  return pt_resolve(pid, kLoadStartModuleNid) != 0 &&
         pt_resolve(pid, kPthreadCreateNid) != 0;
}

void reconcile_for_session(pid_t pid, std::string_view title_id,
                           const max::target::SessionCancelToken &token) {
  Runtime &current = runtime();
  for (uint32_t waited = 0; waited <= kBigAppRegisterWaitMs;
       waited += kBigAppReadyPollMs) {
    if (token.cancelled() ||
        g_stack_shutting_down.load(std::memory_order_acquire))
      return;
    {
      std::lock_guard<std::mutex> lock(current.mutex);
      if (token.cancelled())
        return;
      max::sprx::SprxTarget observed;
      const auto check =
          check_lifecycle_target(current, pid, title_id, &observed);
      if (check == max::sprx::LifecycleTargetCheck::MatchesCurrent) {
        log_report("big-app-start", current.manager.reconcile());
        return;
      }
      if (check == max::sprx::LifecycleTargetCheck::Dead ||
          check == max::sprx::LifecycleTargetCheck::Superseded) {
        LOG_DEBUG("[sprx-manager] skipping SPRX reconcile pid=%d tid=%.*s "
                  "current_pid=%d current_tid=%s",
                  static_cast<int>(pid), static_cast<int>(title_id.size()),
                  title_id.data(), static_cast<int>(observed.pid),
                  observed.title_id.c_str());
        return;
      }
    }
    if (waited < kBigAppRegisterWaitMs &&
        !token.sleep_ms(kBigAppReadyPollMs)) {
      return;
    }
  }
  LOG_DEBUG("[sprx-manager] lifecycle target stayed unavailable pid=%d tid=%.*s",
            static_cast<int>(pid), static_cast<int>(title_id.size()),
            title_id.data());
}

void on_big_app_exited(pid_t pid, uint32_t app_id,
                       std::string_view title_id) {
  LOG_INFO("[sprx-manager] target exited pid=%d appid=%u tid=%.*s",
           static_cast<int>(pid), app_id, static_cast<int>(title_id.size()),
           title_id.data());
}

void stop() {
  Runtime &current = runtime();
  std::lock_guard<std::mutex> lock(current.mutex);
  current.manager.stop();
  LOG_INFO("[sprx-manager] stopped target-bound modules");
}

} // namespace max::daemon::sprx_plugins

bool target_kernel_read_ucred(
    pid_t pid, max::target::TargetCredSnapshot &out) noexcept {
  return max::daemon::sprx_plugins::read_ucred_snapshot(pid, out);
}

bool target_kernel_write_ucred(
    pid_t pid, const max::target::TargetCredSnapshot &in) noexcept {
  return max::daemon::sprx_plugins::write_ucred_snapshot(pid, in);
}
