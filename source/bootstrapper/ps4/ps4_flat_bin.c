#include <stddef.h>
#include <stdint.h>

#include "LzmaDec.h"

#define PAGE_SIZE 0x4000ULL
#define TRUNC_PG(x) ((x) & ~(PAGE_SIZE - 1ULL))
#define ROUND_PG(x) (((x) + (PAGE_SIZE - 1ULL)) & ~(PAGE_SIZE - 1ULL))

#define SYS_close 6
#define SYS_munmap 73
#define SYS_socket 97
#define SYS_connect 98
#define SYS_sendto 133
#define SYS_shutdown 134
#define SYS_nanosleep 240
#define SYS_mmap 477
#define SYS_mdbg_service 601

#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_PRIVATE 0x0002
#define MAP_ANONYMOUS 0x1000

#define AF_INET 2
#define SOCK_STREAM 1
#define SHUT_WR 1
#define ELFLDR_PORT 9021

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define SHT_RELA 4
#define DT_NULL 0
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define R_X86_64_RELATIVE 8

typedef struct {
  uint8_t e_ident[16];
  uint16_t e_type;
  uint16_t e_machine;
  uint32_t e_version;
  uint64_t e_entry;
  uint64_t e_phoff;
  uint64_t e_shoff;
  uint32_t e_flags;
  uint16_t e_ehsize;
  uint16_t e_phentsize;
  uint16_t e_phnum;
  uint16_t e_shentsize;
  uint16_t e_shnum;
  uint16_t e_shstrndx;
} Elf64_Ehdr_Flat;

typedef struct {
  uint32_t p_type;
  uint32_t p_flags;
  uint64_t p_offset;
  uint64_t p_vaddr;
  uint64_t p_paddr;
  uint64_t p_filesz;
  uint64_t p_memsz;
  uint64_t p_align;
} Elf64_Phdr_Flat;

typedef struct {
  uint32_t sh_name;
  uint32_t sh_type;
  uint64_t sh_flags;
  uint64_t sh_addr;
  uint64_t sh_offset;
  uint64_t sh_size;
  uint32_t sh_link;
  uint32_t sh_info;
  uint64_t sh_addralign;
  uint64_t sh_entsize;
} Elf64_Shdr_Flat;

typedef struct {
  int64_t d_tag;
  uint64_t d_val;
} Elf64_Dyn_Flat;

typedef struct {
  uint64_t r_offset;
  uint64_t r_info;
  int64_t r_addend;
} Elf64_Rela_Flat;

typedef struct {
  uint8_t sin_len;
  uint8_t sin_family;
  uint16_t sin_port;
  uint32_t sin_addr;
  uint8_t sin_zero[8];
} SockAddrInBsd;

typedef struct {
  uint8_t *base;
  size_t size;
  size_t used;
} BumpArena;

extern const uint8_t maxhen_elf_lzma_start[] __attribute__((visibility("hidden")));
extern const uint8_t maxhen_elf_lzma_end[] __attribute__((visibility("hidden")));
#if defined(MAXHEN_HAS_EMBEDDED_ELFLDR) && MAXHEN_HAS_EMBEDDED_ELFLDR
extern const uint8_t ps4_elfldr_lzma_start[] __attribute__((visibility("hidden")));
extern const uint8_t ps4_elfldr_lzma_end[] __attribute__((visibility("hidden")));
#endif

__attribute__((visibility("hidden"))) void *memcpy(void *dst, const void *src,
                                                    size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  for (size_t i = 0; i < n; i++) {
    d[i] = s[i];
  }
  return dst;
}

__attribute__((visibility("hidden"))) void *memset(void *dst, int c, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  for (size_t i = 0; i < n; i++) {
    d[i] = (uint8_t)c;
  }
  return dst;
}

__attribute__((visibility("hidden"))) void *memmove(void *dst, const void *src,
                                                     size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  if (d < s) {
    for (size_t i = 0; i < n; i++) {
      d[i] = s[i];
    }
  } else if (d > s) {
    for (size_t i = n; i > 0; i--) {
      d[i - 1] = s[i - 1];
    }
  }
  return dst;
}

static inline long ps4_syscall(long n, long a, long b, long c, long d, long e,
                               long f) {
  register long r10 __asm__("r10") = d;
  register long r8 __asm__("r8") = e;
  register long r9 __asm__("r9") = f;
  unsigned long ret;
  char failed;

  __asm__ __volatile__("syscall"
                       : "=a"(ret), "=@ccc"(failed), "+r"(r10), "+r"(r8),
                         "+r"(r9)
                       : "a"(n), "D"(a), "S"(b), "d"(c)
                       : "rcx", "r11", "memory");

  return failed ? -(long)ret : (long)ret;
}

static inline void klog_puts(const char *msg) {
  ps4_syscall(SYS_mdbg_service, 7, (long)msg, 0, 0, 0, 0);
}

static inline void *sys_mmap_anon(size_t size, int prot) {
  long res = ps4_syscall(SYS_mmap, 0, (long)size, prot,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return res < 0 ? NULL : (void *)res;
}

static inline void sys_munmap_anon(void *addr, size_t size) {
  if (addr && size) {
    ps4_syscall(SYS_munmap, (long)addr, (long)size, 0, 0, 0, 0);
  }
}

static void *arena_alloc(ISzAllocPtr p, size_t size) {
  BumpArena *arena = (BumpArena *)p;
  size_t aligned = (size + 15ULL) & ~15ULL;
  if (!arena || !arena->base || aligned > arena->size - arena->used) {
    return NULL;
  }
  void *ptr = arena->base + arena->used;
  arena->used += aligned;
  return ptr;
}

typedef struct {
  ISzAlloc vt;
  BumpArena arena;
} LzmaArenaAlloc;

static void *lzma_alloc_cb(ISzAllocPtr p, size_t size) {
  LzmaArenaAlloc *ctx = (LzmaArenaAlloc *)p;
  return arena_alloc((ISzAllocPtr)&ctx->arena, size);
}

static void lzma_free_cb(ISzAllocPtr p, void *address) {
  (void)p;
  (void)address;
}

static int try_send_to_elfldr(const uint8_t *elf, size_t size) {
  long fd = ps4_syscall(SYS_socket, AF_INET, SOCK_STREAM, 0, 0, 0, 0);
  if (fd < 0) {
    return -1;
  }

  SockAddrInBsd addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_len = sizeof(addr);
  addr.sin_family = AF_INET;
  addr.sin_port = (uint16_t)((ELFLDR_PORT << 8) | (ELFLDR_PORT >> 8));
  addr.sin_addr = 0x0100007fU;

  if (ps4_syscall(SYS_connect, fd, (long)&addr, (long)sizeof(addr), 0, 0, 0) <
      0) {
    ps4_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
    return -1;
  }

  size_t sent = 0;
  while (sent < size) {
    long n = ps4_syscall(SYS_sendto, fd, (long)(elf + sent),
                         (long)(size - sent), 0, 0, 0);
    if (n <= 0) {
      ps4_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
      return -1;
    }
    sent += (size_t)n;
  }

  ps4_syscall(SYS_shutdown, fd, SHUT_WR, 0, 0, 0, 0);
  ps4_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
  return 0;
}

static void apply_rela_entries(uint8_t *img, uint64_t min_vaddr,
                               const Elf64_Rela_Flat *rela, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if ((rela[i].r_info & 0xffffffffULL) == R_X86_64_RELATIVE) {
      uint64_t *slot = (uint64_t *)(img + (rela[i].r_offset - min_vaddr));
      *slot = (uint64_t)(img + ((uint64_t)rela[i].r_addend - min_vaddr));
    }
  }
}

static int exec_elf_in_process(uint8_t *elf_buf, size_t elf_size,
                               size_t elf_map_size, void *args) {
  if (elf_size < sizeof(Elf64_Ehdr_Flat)) {
    klog_puts("[MaxHEN] flat-bin: ELF too small\n");
    sys_munmap_anon(elf_buf, elf_map_size);
    return -1;
  }

  const Elf64_Ehdr_Flat *ehdr = (const Elf64_Ehdr_Flat *)elf_buf;
  if (ehdr->e_ident[0] != 0x7f || ehdr->e_ident[1] != 'E' ||
      ehdr->e_ident[2] != 'L' || ehdr->e_ident[3] != 'F') {
    klog_puts("[MaxHEN] flat-bin: invalid ELF magic\n");
    sys_munmap_anon(elf_buf, elf_map_size);
    return -1;
  }

  const Elf64_Phdr_Flat *phdr =
      (const Elf64_Phdr_Flat *)(elf_buf + ehdr->e_phoff);
  uint64_t min_vaddr = ~0ULL;
  uint64_t max_vaddr = 0;

  for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
    if (phdr[i].p_type != PT_LOAD || phdr[i].p_memsz == 0) {
      continue;
    }
    if (phdr[i].p_vaddr < min_vaddr) {
      min_vaddr = phdr[i].p_vaddr;
    }
    uint64_t seg_end = phdr[i].p_vaddr + phdr[i].p_memsz;
    if (seg_end > max_vaddr) {
      max_vaddr = seg_end;
    }
  }

  if (min_vaddr == ~0ULL || max_vaddr <= min_vaddr) {
    klog_puts("[MaxHEN] flat-bin: no PT_LOAD segments\n");
    sys_munmap_anon(elf_buf, elf_map_size);
    return -1;
  }

  min_vaddr = TRUNC_PG(min_vaddr);
  max_vaddr = ROUND_PG(max_vaddr);
  size_t img_size = (size_t)(max_vaddr - min_vaddr);

  uint8_t *img =
      (uint8_t *)sys_mmap_anon(img_size, PROT_READ | PROT_WRITE | PROT_EXEC);
  if (!img) {
    klog_puts("[MaxHEN] flat-bin: mmap image failed\n");
    sys_munmap_anon(elf_buf, elf_map_size);
    return -2;
  }

  const Elf64_Phdr_Flat *dyn_phdr = NULL;
  for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
    if (phdr[i].p_type == PT_LOAD && phdr[i].p_filesz > 0) {
      memcpy(img + (phdr[i].p_vaddr - min_vaddr), elf_buf + phdr[i].p_offset,
             (size_t)phdr[i].p_filesz);
    } else if (phdr[i].p_type == PT_DYNAMIC) {
      dyn_phdr = &phdr[i];
    }
  }

  int applied_dyn_rela = 0;
  if (dyn_phdr && dyn_phdr->p_memsz >= sizeof(Elf64_Dyn_Flat)) {
    const Elf64_Dyn_Flat *dyn =
        (const Elf64_Dyn_Flat *)(img + (dyn_phdr->p_vaddr - min_vaddr));
    uint64_t rela_vaddr = 0;
    uint64_t rela_sz = 0;
    uint64_t rela_ent = sizeof(Elf64_Rela_Flat);
    for (size_t i = 0;
         i < dyn_phdr->p_memsz / sizeof(Elf64_Dyn_Flat) && dyn[i].d_tag != DT_NULL;
         i++) {
      if (dyn[i].d_tag == DT_RELA) {
        rela_vaddr = dyn[i].d_val;
      } else if (dyn[i].d_tag == DT_RELASZ) {
        rela_sz = dyn[i].d_val;
      } else if (dyn[i].d_tag == DT_RELAENT && dyn[i].d_val != 0) {
        rela_ent = dyn[i].d_val;
      }
    }
    if (rela_vaddr && rela_sz && rela_ent == sizeof(Elf64_Rela_Flat)) {
      const Elf64_Rela_Flat *rela =
          (const Elf64_Rela_Flat *)(img + (rela_vaddr - min_vaddr));
      apply_rela_entries(img, min_vaddr, rela, (size_t)(rela_sz / rela_ent));
      applied_dyn_rela = 1;
    }
  }

  if (!applied_dyn_rela && ehdr->e_shoff && ehdr->e_shnum) {
    const Elf64_Shdr_Flat *shdr =
        (const Elf64_Shdr_Flat *)(elf_buf + ehdr->e_shoff);
    for (uint16_t i = 0; i < ehdr->e_shnum; i++) {
      if (shdr[i].sh_type == SHT_RELA && shdr[i].sh_size > 0) {
        const Elf64_Rela_Flat *rela =
            (const Elf64_Rela_Flat *)(elf_buf + shdr[i].sh_offset);
        apply_rela_entries(img, min_vaddr, rela,
                           (size_t)(shdr[i].sh_size / sizeof(Elf64_Rela_Flat)));
      }
    }
  }

  uint64_t entry_offset = ehdr->e_entry - min_vaddr;
  sys_munmap_anon(elf_buf, elf_map_size);

  int (*entry)(void *) = (int (*)(void *))(img + entry_offset);
  int rc = entry(args);
  sys_munmap_anon(img, img_size);
  return rc;
}

static uint8_t *lzma_decompress_blob(const uint8_t *blob, size_t blob_size,
                                     int prot, size_t *map_size_out,
                                     uint64_t *unpacked_size_out) {
  if (!blob || blob_size <= 13) {
    klog_puts("[MaxHEN] flat-bin: invalid compressed blob\n");
    return NULL;
  }

  uint64_t unpacked_size = 0;
  for (size_t i = 0; i < 8; i++) {
    unpacked_size |= ((uint64_t)blob[5 + i]) << (i * 8);
  }
  if (unpacked_size == 0 || unpacked_size > (64ULL * 1024ULL * 1024ULL)) {
    klog_puts("[MaxHEN] flat-bin: invalid unpacked size\n");
    return NULL;
  }

  size_t map_size = (size_t)ROUND_PG(unpacked_size);
  uint8_t *out_buf = (uint8_t *)sys_mmap_anon(map_size, prot);
  if (!out_buf) {
    klog_puts("[MaxHEN] flat-bin: mmap unpack buf failed\n");
    return NULL;
  }

  const size_t arena_size = (size_t)ROUND_PG(256ULL * 1024ULL);
  uint8_t *arena_mem =
      (uint8_t *)sys_mmap_anon(arena_size, PROT_READ | PROT_WRITE);
  if (!arena_mem) {
    klog_puts("[MaxHEN] flat-bin: mmap arena failed\n");
    sys_munmap_anon(out_buf, map_size);
    return NULL;
  }

  LzmaArenaAlloc alloc;
  alloc.vt.Alloc = lzma_alloc_cb;
  alloc.vt.Free = lzma_free_cb;
  alloc.arena.base = arena_mem;
  alloc.arena.size = arena_size;
  alloc.arena.used = 0;

  SizeT dest_len = (SizeT)unpacked_size;
  SizeT src_len = (SizeT)(blob_size - 13);
  ELzmaStatus status = LZMA_STATUS_NOT_SPECIFIED;
  SRes res = LzmaDecode(out_buf, &dest_len, blob + 13, &src_len, blob, 5,
                        LZMA_FINISH_ANY, &status, &alloc.vt);
  sys_munmap_anon(arena_mem, arena_size);

  if (res != SZ_OK || dest_len != (SizeT)unpacked_size) {
    klog_puts("[MaxHEN] flat-bin: LzmaDecode failed\n");
    sys_munmap_anon(out_buf, map_size);
    return NULL;
  }

  *map_size_out = map_size;
  *unpacked_size_out = unpacked_size;
  return out_buf;
}

#if defined(MAXHEN_HAS_EMBEDDED_ELFLDR) && MAXHEN_HAS_EMBEDDED_ELFLDR
static int is_elfldr_listening(void) {
  long fd = ps4_syscall(SYS_socket, AF_INET, SOCK_STREAM, 0, 0, 0, 0);
  if (fd < 0) {
    return 0;
  }
  SockAddrInBsd addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_len = sizeof(addr);
  addr.sin_family = AF_INET;
  addr.sin_port = (uint16_t)((ELFLDR_PORT << 8) | (ELFLDR_PORT >> 8));
  addr.sin_addr = 0x0100007fU;
  long rc =
      ps4_syscall(SYS_connect, fd, (long)&addr, (long)sizeof(addr), 0, 0, 0);
  ps4_syscall(SYS_close, fd, 0, 0, 0, 0, 0);
  return rc == 0;
}

static void sleep_ms(long ms) {
  struct {
    long tv_sec;
    long tv_nsec;
  } req;
  req.tv_sec = ms / 1000;
  req.tv_nsec = (ms % 1000) * 1000000L;
  ps4_syscall(SYS_nanosleep, (long)&req, 0, 0, 0, 0, 0);
}
#endif

__attribute__((section(".text._start"))) int _start(void *args) {
#if defined(MAXHEN_HAS_EMBEDDED_ELFLDR) && MAXHEN_HAS_EMBEDDED_ELFLDR
  if (!is_elfldr_listening()) {
    size_t ldr_map_size = 0;
    uint64_t ldr_size = 0;
    uint8_t *ldr_buf = lzma_decompress_blob(
        ps4_elfldr_lzma_start,
        (size_t)(ps4_elfldr_lzma_end - ps4_elfldr_lzma_start),
        PROT_READ | PROT_WRITE | PROT_EXEC, &ldr_map_size, &ldr_size);
    if (ldr_buf) {
      void (*ldr_entry)(void *) = (void (*)(void *))ldr_buf;
      ldr_entry(args);
      sys_munmap_anon(ldr_buf, ldr_map_size);
      for (int attempt = 0; attempt < 50 && !is_elfldr_listening(); attempt++) {
        sleep_ms(100);
      }
    }
  }
#endif

  size_t elf_map_size = 0;
  uint64_t unpacked_size = 0;
  uint8_t *elf_buf = lzma_decompress_blob(
      maxhen_elf_lzma_start,
      (size_t)(maxhen_elf_lzma_end - maxhen_elf_lzma_start),
      PROT_READ | PROT_WRITE, &elf_map_size, &unpacked_size);
  if (!elf_buf) {
    return -1;
  }

  if (try_send_to_elfldr(elf_buf, (size_t)unpacked_size) == 0) {
    klog_puts("[MaxHEN] flat-bin: sent MaxHEN-PS4.elf to :9021\n");
    sys_munmap_anon(elf_buf, elf_map_size);
    return 0;
  }

  klog_puts("[MaxHEN] flat-bin: :9021 unavailable, executing ELF directly\n");
  return exec_elf_in_process(elf_buf, (size_t)unpacked_size, elf_map_size,
                             args);
}
