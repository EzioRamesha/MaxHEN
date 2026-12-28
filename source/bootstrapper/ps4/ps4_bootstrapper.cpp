/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * PS4 (__ORBIS__) unified MaxHEN-PS4.elf bootstrapper:
 * - Detects PS4 firmware (5.05 - 13.00) via ps4_fw_offsets.hpp
 * - Stages embedded PS4 shellui.elf into /data/MaxHEN/bin/shellui.elf
 * - Probes existing ShellUI guard on 127.0.0.1:9088
 * - Locates SceShellUI PID, attaches via ptrace (libmax_elfldr pt.c),
 *   maps PT_LOAD segments, applies R_X86_64_RELATIVE / symbol relocations,
 *   and spawns shellui_entry via remote scePthreadCreate
 */

#include <max/console.h>
#include <max/kernel_sdk.h>
#include <max/klog_sdk.h>
#include <max/log.h>
#include <max/notify.h>
#include <max/proc.h>
#include <elfldr_remote.h>
#include <max/pt.h>
#include <max/settings.hpp>
#include <max/version.h>

#include "../../platform/ps4/ps4_fw_offsets.hpp"

#include <LzmaDec.h>
#include <arpa/inet.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>

__asm__(
    ".section .rodata\n"
    ".global ps4_shellui_lzma_start\n"
    ".type ps4_shellui_lzma_start, @object\n"
    ".align 16\n"
    "ps4_shellui_lzma_start:\n"
    ".incbin \"" MAXHEN_PS4_SHELLUI_LZMA "\"\n"
    "ps4_shellui_lzma_end:\n"
    ".global ps4_shellui_lzma_size\n"
    ".type ps4_shellui_lzma_size, @object\n"
    ".align 4\n"
    "ps4_shellui_lzma_size:\n"
    ".int ps4_shellui_lzma_end - ps4_shellui_lzma_start\n"
    ".global ps4_daemon_lzma_start\n"
    ".type ps4_daemon_lzma_start, @object\n"
    ".align 16\n"
    "ps4_daemon_lzma_start:\n"
    ".incbin \"" MAXHEN_PS4_DAEMON_LZMA "\"\n"
    "ps4_daemon_lzma_end:\n"
    ".global ps4_daemon_lzma_size\n"
    ".type ps4_daemon_lzma_size, @object\n"
    ".align 4\n"
    "ps4_daemon_lzma_size:\n"
    ".int ps4_daemon_lzma_end - ps4_daemon_lzma_start\n");

extern "C" {
extern const uint8_t ps4_shellui_lzma_start[];
extern const int ps4_shellui_lzma_size;
extern const uint8_t ps4_daemon_lzma_start[];
extern const int ps4_daemon_lzma_size;
}

namespace {

constexpr uint16_t kGuardPort = 9088;
constexpr size_t kPs4PageSize = 0x4000;
constexpr uint64_t kPs4PtraceAuthId = 0x3801000000000013ULL;
constexpr const char *kBaseDir = "/data/MaxHEN";
constexpr const char *kStageDir = "/data/MaxHEN/bin";
constexpr const char *kStageShellui = "/data/MaxHEN/bin/shellui.elf";
constexpr const char *kStageDaemon = "/data/MaxHEN/bin/daemon.elf";

// Temporarily escapes the host process sandbox (WebKit / Vue / BinLoader) and
// raises privileges to root + PS4 debugger authid for staging and ptrace
// injection, restoring the host's credentials on scope exit.
struct ScopedPs4Privilege {
  intptr_t rootdir = 0;
  intptr_t jaildir = 0;
  intptr_t currdir = 0;
  intptr_t prison = 0;
  uid_t uid = 0;
  uid_t ruid = 0;
  uid_t svuid = 0;
  gid_t rgid = 0;
  gid_t svgid = 0;
  uint64_t authid = 0;
  uint64_t attrs = 0;
  uint8_t caps[16]{};
  bool has_caps = false;
  bool elevated = false;

  ScopedPs4Privilege() {
    rootdir = kernel_get_proc_rootdir(-1);
    jaildir = kernel_get_proc_jaildir(-1);
    currdir = kernel_get_proc_currdir(-1);
    prison = kernel_get_ucred_prison(-1);
    uid = kernel_get_ucred_uid(-1);
    ruid = kernel_get_ucred_ruid(-1);
    svuid = kernel_get_ucred_svuid(-1);
    rgid = kernel_get_ucred_rgid(-1);
    svgid = kernel_get_ucred_svgid(-1);
    authid = kernel_get_ucred_authid(-1);
    attrs = kernel_get_ucred_attrs(-1);
    has_caps = (kernel_get_ucred_caps(-1, caps) == 0);

    if (KERNEL_ADDRESS_ROOTVNODE != 0) {
      (void)kernel_set_proc_rootdir(-1, KERNEL_ADDRESS_ROOTVNODE);
      (void)kernel_set_proc_jaildir(-1, KERNEL_ADDRESS_ROOTVNODE);
    }
    if (KERNEL_ADDRESS_PRISON0 != 0) {
      (void)kernel_set_ucred_prison(-1, KERNEL_ADDRESS_PRISON0);
    }
    (void)kernel_set_ucred_uid(-1, 0);
    (void)kernel_set_ucred_ruid(-1, 0);
    (void)kernel_set_ucred_svuid(-1, 0);
    (void)kernel_set_ucred_rgid(-1, 0);
    (void)kernel_set_ucred_svgid(-1, 0);
    uint8_t full_caps[16];
    std::memset(full_caps, 0xff, sizeof(full_caps));
    (void)kernel_set_ucred_caps(-1, full_caps);
    (void)kernel_set_ucred_authid(-1, kPs4PtraceAuthId);
    (void)kernel_set_ucred_attrs(-1, 0x80ULL);
    elevated = true;
  }

  ~ScopedPs4Privilege() {
    if (!elevated)
      return;
    (void)kernel_set_ucred_attrs(-1, attrs);
    if (authid != 0)
      (void)kernel_set_ucred_authid(-1, authid);
    if (has_caps)
      (void)kernel_set_ucred_caps(-1, caps);
    (void)kernel_set_ucred_svgid(-1, svgid);
    (void)kernel_set_ucred_rgid(-1, rgid);
    (void)kernel_set_ucred_svuid(-1, svuid);
    (void)kernel_set_ucred_ruid(-1, ruid);
    (void)kernel_set_ucred_uid(-1, uid);
    if (prison != 0)
      (void)kernel_set_ucred_prison(-1, prison);
    if (jaildir != 0)
      (void)kernel_set_proc_jaildir(-1, jaildir);
    if (rootdir != 0)
      (void)kernel_set_proc_rootdir(-1, rootdir);
    if (currdir != 0)
      (void)kernel_set_proc_currdir(-1, currdir);
  }
};

size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

bool probe_shellui_guard() {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0)
    return false;
  struct timeval tv {
    1, 0
  };
  (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(kGuardPort);
  uint32_t ping = 1;
  uintptr_t reply = 0;
  bool alive = false;
  if (::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) ==
          0 &&
      ::send(fd, &ping, sizeof(ping), 0) == static_cast<ssize_t>(sizeof(ping)) &&
      ::recv(fd, &reply, sizeof(reply), 0) ==
          static_cast<ssize_t>(sizeof(reply))) {
    alive = (reply != 0);
  }
  ::close(fd);
  return alive;
}

bool stage_blob(const char *path, const uint8_t *data, int sz) {
  (void)::mkdir("/data/MaxHEN", 0777);
  (void)::mkdir(kStageDir, 0777);
  if (!data || sz <= 0)
    return false;
  std::string tmp_path = std::string(path) + ".tmp";
  const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0755);
  if (fd < 0)
    return false;
  size_t off = 0;
  while (off < static_cast<size_t>(sz)) {
    const ssize_t w = ::write(fd, data + off, static_cast<size_t>(sz) - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    if (w == 0)
      break;
    off += static_cast<size_t>(w);
  }
  ::close(fd);
  if (off != static_cast<size_t>(sz)) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  if (::rename(tmp_path.c_str(), path) != 0) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  return true;
}

void *lzma_alloc_fn(ISzAllocPtr, size_t size) { return std::malloc(size); }
void lzma_free_fn(ISzAllocPtr, void *address) { std::free(address); }

bool decompress_lzma_blob(const uint8_t *src, int src_size_in,
                          std::vector<uint8_t> &out) {
  if (!src || src_size_in <= 13)
    return false;
  uint64_t uncomp_sz = 0;
  for (int i = 0; i < 8; ++i)
    uncomp_sz |= static_cast<uint64_t>(src[5 + i]) << (i * 8);
  if (uncomp_sz == 0 || uncomp_sz > 64ULL * 1024 * 1024)
    return false;
  out.resize(static_cast<size_t>(uncomp_sz));
  SizeT dest_len = out.size();
  SizeT src_len = static_cast<SizeT>(src_size_in - 13);
  ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
  ISzAlloc alloc{lzma_alloc_fn, lzma_free_fn};
  const SRes rc = LzmaDecode(out.data(), &dest_len, src + 13, &src_len, src, 5,
                             LZMA_FINISH_END, &status, &alloc);
  if (rc != SZ_OK || dest_len != out.size()) {
    out.clear();
    return false;
  }
  return true;
}

pid_t find_shellui_pid() {
  for (pid_t pid = 1; pid < 4096; ++pid) {
    if (get_module_handle(pid, "libmonosgen-2.0.sprx") > 0 &&
        get_module_handle(pid, "libSceSystemService.sprx") > 0) {
      return pid;
    }
  }
  return -1;
}

uintptr_t resolve_remote_symbol(pid_t pid, const char *sym_name) {
  static constexpr const char *kLibs[] = {
      "libkernel_sys.sprx",
      "libkernel.sprx",
      "libSceLibcInternal.sprx",
      "libmonosgen-2.0.sprx",
      "libSceSystemService.sprx",
  };
  for (const char *lib : kLibs) {
    const int h = get_module_handle(pid, lib);
    if (h <= 0)
      continue;
    const uintptr_t addr = static_cast<uintptr_t>(
        kernel_dynlib_dlsym(pid, static_cast<uint32_t>(h), sym_name));
    if (addr != 0)
      return addr;
  }
  return 0;
}

bool inject_elf_into_shellui(pid_t pid, const uint8_t *elf, size_t elf_size) {
  if (!elf || elf_size < sizeof(Elf64_Ehdr))
    return false;
  const auto *ehdr = reinterpret_cast<const Elf64_Ehdr *>(elf);
  if (std::memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 ||
      ehdr->e_ident[EI_CLASS] != ELFCLASS64) {
    klog_printf("[MaxHEN-PS4] invalid ELF64 header\n");
    return false;
  }

  if (ehdr->e_phentsize < sizeof(Elf64_Phdr) || ehdr->e_phnum == 0 ||
      ehdr->e_phoff > elf_size) {
    return false;
  }
  const size_t ph_table_bytes =
      static_cast<size_t>(ehdr->e_phnum) * static_cast<size_t>(ehdr->e_phentsize);
  if (ph_table_bytes / static_cast<size_t>(ehdr->e_phentsize) != ehdr->e_phnum ||
      ehdr->e_phoff + ph_table_bytes > elf_size) {
    return false;
  }

  uintptr_t min_vaddr = UINTPTR_MAX;
  uintptr_t max_vaddr = 0;
  const Elf64_Phdr *dyn_phdr = nullptr;
  for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
    const auto *ph = reinterpret_cast<const Elf64_Phdr *>(
        elf + ehdr->e_phoff + static_cast<size_t>(i) * ehdr->e_phentsize);
    if (ph->p_type == PT_LOAD) {
      if (ph->p_vaddr > UINTPTR_MAX - ph->p_memsz ||
          ph->p_offset > elf_size || ph->p_filesz > elf_size - ph->p_offset) {
        return false;
      }
      if (ph->p_vaddr < min_vaddr)
        min_vaddr = ph->p_vaddr;
      if (ph->p_vaddr + ph->p_memsz > max_vaddr)
        max_vaddr = ph->p_vaddr + ph->p_memsz;
    } else if (ph->p_type == PT_DYNAMIC) {
      dyn_phdr = ph;
    }
  }
  if (min_vaddr >= max_vaddr || ehdr->e_entry < min_vaddr ||
      ehdr->e_entry >= max_vaddr) {
    return false;
  }

  const size_t image_size = align_up(max_vaddr - min_vaddr, kPs4PageSize);
  std::vector<uint8_t> image(image_size, 0);
  for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
    const auto *ph = reinterpret_cast<const Elf64_Phdr *>(
        elf + ehdr->e_phoff + static_cast<size_t>(i) * ehdr->e_phentsize);
    if (ph->p_type == PT_LOAD && ph->p_filesz > 0) {
      const size_t dst_off = static_cast<size_t>(ph->p_vaddr - min_vaddr);
      if (dst_off > image_size || ph->p_filesz > image_size - dst_off)
        return false;
      std::memcpy(image.data() + dst_off, elf + ph->p_offset, ph->p_filesz);
    }
  }

  uintptr_t pthread_create = resolve_remote_symbol(pid, "scePthreadCreate");
  if (!pthread_create) {
    pthread_create = static_cast<uintptr_t>(
        kernel_dynlib_dlsym(pid, 0x1, "scePthreadCreate"));
  }
  if (!pthread_create) {
    pthread_create = static_cast<uintptr_t>(
        kernel_dynlib_dlsym(pid, 0x2001, "scePthreadCreate"));
  }
  if (!pthread_create) {
    klog_printf("[MaxHEN-PS4] scePthreadCreate not found in SceShellUI\n");
    return false;
  }

  if (pt_attach(pid) != 0) {
    klog_printf("[MaxHEN-PS4] pt_attach(%d) failed\n", static_cast<int>(pid));
    return false;
  }

  const intptr_t remote_base =
      pt_mmap(pid, 0, image_size, PROT_READ | PROT_WRITE | PROT_EXEC,
              MAP_PRIVATE | MAP_ANON, -1, 0);
  if (remote_base <= 0) {
    klog_printf("[MaxHEN-PS4] pt_mmap(%zu) failed\n", image_size);
    (void)pt_detach(pid, 0);
    return false;
  }

  // Apply R_X86_64_RELATIVE / GLOB_DAT / JUMP_SLOT relocations in local image
  bool reloc_ok = true;
  if (dyn_phdr) {
    if (dyn_phdr->p_vaddr < min_vaddr ||
        dyn_phdr->p_vaddr - min_vaddr + sizeof(Elf64_Dyn) > image.size()) {
      reloc_ok = false;
    }
    const size_t dyn_off = static_cast<size_t>(dyn_phdr->p_vaddr - min_vaddr);
    const size_t dyn_max = (image.size() - dyn_off) / sizeof(Elf64_Dyn);
    const auto *dyn =
        reinterpret_cast<const Elf64_Dyn *>(image.data() + dyn_off);
    uintptr_t rela_va = 0, jmprel_va = 0, symtab_va = 0, strtab_va = 0;
    size_t rela_sz = 0, jmprel_sz = 0, strtab_sz = 0;
    for (size_t di = 0; reloc_ok && di < dyn_max && dyn[di].d_tag != DT_NULL;
         ++di) {
      switch (dyn[di].d_tag) {
      case DT_RELA:
        rela_va = dyn[di].d_un.d_ptr;
        break;
      case DT_RELASZ:
        rela_sz = dyn[di].d_un.d_val;
        break;
      case DT_JMPREL:
        jmprel_va = dyn[di].d_un.d_ptr;
        break;
      case DT_PLTRELSZ:
        jmprel_sz = dyn[di].d_un.d_val;
        break;
      case DT_SYMTAB:
        symtab_va = dyn[di].d_un.d_ptr;
        break;
      case DT_STRTAB:
        strtab_va = dyn[di].d_un.d_ptr;
        break;
      case DT_STRSZ:
        strtab_sz = dyn[di].d_un.d_val;
        break;
      default:
        break;
      }
    }

    auto apply_rela_table = [&](uintptr_t table_va, size_t table_sz) -> bool {
      if (!table_va || table_sz == 0)
        return true;
      if (table_va < min_vaddr)
        return false;
      const size_t tbl_off = static_cast<size_t>(table_va - min_vaddr);
      if (tbl_off > image.size() || table_sz > image.size() - tbl_off)
        return false;
      const auto *relas =
          reinterpret_cast<const Elf64_Rela *>(image.data() + tbl_off);
      const size_t count = table_sz / sizeof(Elf64_Rela);
      size_t sym_off = 0;
      size_t sym_count = 0;
      if (symtab_va >= min_vaddr && symtab_va - min_vaddr < image.size()) {
        sym_off = static_cast<size_t>(symtab_va - min_vaddr);
        sym_count = (image.size() - sym_off) / sizeof(Elf64_Sym);
      }
      const auto *syms =
          sym_count > 0
              ? reinterpret_cast<const Elf64_Sym *>(image.data() + sym_off)
              : nullptr;
      size_t str_off = 0;
      size_t str_limit = 0;
      if (strtab_va >= min_vaddr && strtab_va - min_vaddr < image.size()) {
        str_off = static_cast<size_t>(strtab_va - min_vaddr);
        const size_t avail = image.size() - str_off;
        str_limit = (strtab_sz > 0 && strtab_sz <= avail) ? strtab_sz : avail;
      }
      const char *strs =
          str_limit > 0
              ? reinterpret_cast<const char *>(image.data() + str_off)
              : nullptr;
      for (size_t i = 0; i < count; ++i) {
        const uint32_t rtype = ELF64_R_TYPE(relas[i].r_info);
        const uint32_t rsym = ELF64_R_SYM(relas[i].r_info);
        if (relas[i].r_offset < min_vaddr)
          return false;
        const size_t dst_off = static_cast<size_t>(relas[i].r_offset - min_vaddr);
        if (dst_off + sizeof(uint64_t) > image.size())
          continue;
        uint64_t val = 0;
        if (rtype == R_X86_64_RELATIVE) {
          val = static_cast<uint64_t>(remote_base) +
                static_cast<uint64_t>(relas[i].r_addend - min_vaddr);
        } else if ((rtype == R_X86_64_GLOB_DAT ||
                    rtype == R_X86_64_JMP_SLOT) &&
                   syms && strs && rsym < sym_count &&
                   syms[rsym].st_name < str_limit) {
          const char *name = strs + syms[rsym].st_name;
          const size_t max_len = str_limit - syms[rsym].st_name;
          if (::strnlen(name, max_len) == max_len)
            return false;
          val = resolve_remote_symbol(pid, name);
          if (val == 0) {
            klog_printf("[MaxHEN-PS4] unresolved symbol in ShellUI ELF: %s\n",
                        name);
            return false;
          }
        } else if (rtype == R_X86_64_GLOB_DAT || rtype == R_X86_64_JMP_SLOT) {
          return false;
        } else {
          continue;
        }
        std::memcpy(image.data() + dst_off, &val, sizeof(val));
      }
      return true;
    };
    if (reloc_ok) {
      reloc_ok = apply_rela_table(rela_va, rela_sz) &&
                 apply_rela_table(jmprel_va, jmprel_sz);
    }
  }

  bool ok =
      reloc_ok && (pt_copyin(pid, image.data(), remote_base, image.size()) == 0);
  intptr_t scratch = 0;
  if (ok) {
    scratch = pt_mmap(pid, 0, kPs4PageSize, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANON, -1, 0);
    if (scratch > 0) {
      const char thr_name[] = "MaxHEN_PS4_UI";
      (void)pt_copyin(pid, thr_name, scratch + 64, sizeof(thr_name));
      const uintptr_t entry =
          static_cast<uintptr_t>(remote_base) + (ehdr->e_entry - min_vaddr);
      const long rc = pt_call(pid, static_cast<intptr_t>(pthread_create),
                              scratch, 0, static_cast<intptr_t>(entry), 0,
                              scratch + 64);
      klog_printf("[MaxHEN-PS4] scePthreadCreate(entry=0x%lx) rc=%ld\n",
                  static_cast<unsigned long>(entry), rc);
      ok = (rc == 0);
    } else {
      ok = false;
    }
  }
  if (!ok) {
    if (scratch > 0)
      (void)pt_munmap(pid, scratch, kPs4PageSize);
    (void)pt_munmap(pid, remote_base, image_size);
  }

  (void)pt_detach(pid, 0);
  return ok;
}

} // namespace

int main(void) {
  ScopedPs4Privilege priv;
  (void)::mkdir(kBaseDir, 0777);
  max_log_configure("Bootstrapper", "/data/MaxHEN/MaxHEN.log");

  const uint16_t fw = max::ps4::detect_fw_hex();
  const auto *fw_info = max::ps4::lookup_fw(fw);
  const char *fw_label = fw_info ? fw_info->label : "generic";
  LOG_INFO("[MaxHEN-PS4] Starting %s %s on FW 0x%04x (%s) — Made by Ezio/Ramesh",
           MAX_CONSOLE_NAME, MAXHEN_VERSION, fw, fw_label);

  std::vector<uint8_t> shellui_elf;
  std::vector<uint8_t> daemon_elf;
  if (!decompress_lzma_blob(ps4_shellui_lzma_start, ps4_shellui_lzma_size,
                            shellui_elf) ||
      !decompress_lzma_blob(ps4_daemon_lzma_start, ps4_daemon_lzma_size,
                            daemon_elf)) {
    LOG_ERROR("[MaxHEN-PS4] failed to decompress embedded PS4 binaries");
    return 1;
  }

  if (!stage_blob(kStageShellui, shellui_elf.data(),
                  static_cast<int>(shellui_elf.size())) ||
      !stage_blob(kStageDaemon, daemon_elf.data(),
                  static_cast<int>(daemon_elf.size()))) {
    LOG_ERROR("[MaxHEN-PS4] failed to stage PS4 binaries");
    return 1;
  }
  LOG_INFO("[MaxHEN-PS4] Staged shellui.elf (%zu B) + daemon.elf (%zu B)",
           shellui_elf.size(), daemon_elf.size());

  if (elfldr_remote_send_bytes_to(9021, daemon_elf.data(), daemon_elf.size())) {
    LOG_INFO("[MaxHEN-PS4] Launched daemon.elf (WebUI :9080, FTP, PKG, Fan, Music)");
    bool daemon_ready = false;
    for (int i = 0; i < 30; ++i) {
      const int s = ::socket(AF_INET, SOCK_STREAM, 0);
      if (s >= 0) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(9080);
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(s, reinterpret_cast<const sockaddr *>(&sa), sizeof(sa)) == 0) {
          daemon_ready = true;
          ::close(s);
          break;
        }
        ::close(s);
      }
      usleep(100000);
    }
    LOG_INFO("[MaxHEN-PS4] daemon.elf :9080 readiness=%s",
             daemon_ready ? "online" : "pending");
  } else {
    LOG_INFO("[MaxHEN-PS4] :9021 elfldr unavailable; daemon.elf staged at %s",
             kStageDaemon);
  }

  if (probe_shellui_guard()) {
    LOG_INFO("[MaxHEN-PS4] ShellUI toolbox already active on :%u", kGuardPort);
    return 0;
  }

  const pid_t ui_pid = find_shellui_pid();
  if (ui_pid < 0) {
    LOG_ERROR("[MaxHEN-PS4] SceShellUI PID not found yet");
    return 1;
  }

  LOG_INFO("[MaxHEN-PS4] Injecting shellui.elf into SceShellUI pid=%d",
           static_cast<int>(ui_pid));
  if (!inject_elf_into_shellui(ui_pid, shellui_elf.data(), shellui_elf.size())) {
    LOG_ERROR("[MaxHEN-PS4] Injection failed for pid=%d",
              static_cast<int>(ui_pid));
    return 1;
  }

  LOG_INFO("[MaxHEN-PS4] Toolbox injected successfully!");
  return 0;
}
