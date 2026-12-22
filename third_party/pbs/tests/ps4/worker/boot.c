// SPDX-License-Identifier: GPL-3.0-or-later
/* Bootstrap orchestration: no ptrace or hardware writes are executed here. */
#include "platform/ps4/worker/boot.h"
#include "platform/ps4/worker/client.h"
#include "platform/ps4/worker/remote.h"
#include "platform/ps4/system/trampoline.h"
#include <assert.h>
#include <elf.h>
#include <string.h>
#include <sys/mman.h>

#define SCRATCH ((intptr_t)0x100000)
#define PRIVATE_SCRATCH UINT64_C(0x200000)
#define THREAD UINT64_C(0x1234)
#define CREATE ((intptr_t)0x300001)
#define DETACH ((intptr_t)0x300002)
#define MMAP ((intptr_t)0x300003)
#define MUNMAP ((intptr_t)0x300004)
#define MPROTECT ((intptr_t)0x300005)
#define MAP_RESULT ((intptr_t)0x90000000)
static int no_cave, no_export, fail_create, fail_thread_read, fail_accept;
static int fail_detach, fail_scratch, fake_elf, expect_mmap, expect_exec;
static int fail_mprotect, munmaps;
static int creates, detaches, ends, opens, exits, calls;
static pbs_worker_call_hook call_hook;
static pbs_worker_read_hook read_hook;
static pbs_worker_write_hook write_hook;

intptr_t pbs_resolve_in(pid_t pid, const char *module, const char *symbol) {
  assert(pid == 47);
  if (!strcmp(module, "libSceAvcap.sprx"))
    return !strcmp(symbol, "sceVshAvcapInit") ? 0x800010940 : 0;
  if (strcmp(module, "libkernel_sys.sprx")) return 0;
  if (!strcmp(symbol, "mmap")) return MMAP;
  if (!strcmp(symbol, "munmap")) return MUNMAP;
  if (!strcmp(symbol, "mprotect")) return MPROTECT;
  if (!strncmp(symbol, "sceKernel", 9)) return 0;
  if (!strcmp(symbol, "pthread_create")) return CREATE;
  if (!strcmp(symbol, "pthread_detach")) return no_export ? 0 : DETACH;
  if (!strcmp(symbol, "scePthreadDetach")) return 0;
  return 0x400001;
}
int pbs_inject_read_at(pbs_inject_t *ctx, intptr_t address, void *out, size_t len) {
  assert(ctx->attached);
  if (address == SCRATCH + 0x700) {
    assert(len == sizeof(uint64_t));
    if (fail_thread_read) return -1;
    uint64_t tid = THREAD;
    memcpy(out, &tid, len);
    return 0;
  }
  if (!len) return -1;
  if (no_cave) return -1;
  if (fake_elf && address == 0x800010000) {
    if (len == 4) { memcpy(out, "\x7f" "ELF", 4); return 0; }
    if (len == sizeof(Elf64_Ehdr)) {
      Elf64_Ehdr eh;
      memset(&eh, 0, sizeof eh);
      memcpy(eh.e_ident, ELFMAG, SELFMAG);
      eh.e_ident[EI_CLASS] = ELFCLASS64;
      eh.e_ident[EI_DATA] = ELFDATA2LSB;
      eh.e_type = ET_DYN;
      eh.e_machine = EM_X86_64;
      eh.e_version = 1;
      eh.e_phoff = sizeof eh;
      eh.e_phentsize = sizeof(Elf64_Phdr);
      eh.e_phnum = 1;
      memcpy(out, &eh, sizeof eh);
      return 0;
    }
  }
  if (fake_elf && address == 0x800010000 + (intptr_t)sizeof(Elf64_Ehdr)) {
    Elf64_Phdr ph;
    memset(&ph, 0, sizeof ph);
    ph.p_type = PT_LOAD;
    ph.p_flags = PF_R | PF_X;
    ph.p_filesz = ph.p_memsz = 0x1000;
    ph.p_align = 0x1000;
    assert(len >= sizeof ph);
    memcpy(out, &ph, sizeof ph);
    return 0;
  }
  memset(out, 0xcc, len);
  return 0;
}
int pbs_inject_write_at(pbs_inject_t *ctx, intptr_t address, const void *in, size_t len) {
  assert(ctx->attached && address > 0 && in && len);
  return 0;
}
long pbs_inject_call_fast(pbs_inject_t *ctx, intptr_t fn, const uint64_t args[6]) {
  assert(ctx->attached);
  if (fn == MMAP) {
    assert(args[0] == 0 && args[1] == 0x4000 && args[4] == (uint64_t)-1);
    return MAP_RESULT;
  }
  if (fn == MUNMAP) {
    assert(args[0] == (uint64_t)MAP_RESULT && args[1] == 0x4000);
    ++munmaps;
    return 0;
  }
  if (fn == MPROTECT) {
    assert(args[0] == (uint64_t)MAP_RESULT && args[1] == 0x4000 &&
           args[2] == (PROT_READ | PROT_EXEC));
    if (fail_mprotect) return fail_mprotect == 2 ? PBS_CALL_TIMEOUT : -1;
    return 0;
  }
  assert(fn == CREATE);
  assert(args[0] == SCRATCH + 0x700 && args[1] == 0 && args[2] && args[3]);
  if (expect_mmap) assert(args[2] == (uint64_t)MAP_RESULT);
  if (expect_exec)
    assert(args[2] >= 0x800010000 && args[2] < 0x800011000);
  assert(args[0] + sizeof(uint64_t) <= SCRATCH + PBS_PS4_CALL_STATE_OFF);
  ++creates;
  return fail_create ? PBS_CALL_TIMEOUT : 0;
}
void pbs_inject_end(pbs_inject_t *ctx) { assert(ctx->attached); ctx->attached = 0; ++ends; }
pid_t pbs_find_pid(const char *name) { assert(!strcmp(name,"SceRemotePlay")); return 47; }
void pbs_inject_set_worker_hooks(pbs_worker_call_hook c, pbs_worker_read_hook r,
                                 pbs_worker_write_hook w) {
  call_hook = c; read_hook = r; write_hook = w;
}
int pbs_worker_link_open(pbs_worker_link *link, unsigned port) {
  assert(!port); ++opens; link->port = 40000; link->cookie = 42; return 0;
}
int pbs_worker_link_accept(pbs_worker_link *link, unsigned timeout) {
  (void)link; assert(timeout == 5000 && ends == 1); return fail_accept ? -1 : 0;
}
int pbs_worker_link_call(pbs_worker_link *link, uint64_t fn, const uint64_t args[6],
                         int64_t *result, unsigned timeout) {
  (void)link; assert(timeout == 4000 && ends == 1); ++calls;
  if (fn == DETACH) { assert(args[0] == THREAD); ++detaches; *result = fail_detach ? -1 : 0; }
  else *result = 7;
  return 0;
}
int pbs_worker_link_copy(pbs_worker_link *link, uint64_t address, void *out,
                         uint32_t len, unsigned timeout) {
  (void)link; (void)address; (void)out; (void)len; (void)timeout; return 0;
}
int pbs_worker_link_write(pbs_worker_link *link, uint64_t address, const void *in,
                          uint32_t len, unsigned timeout) {
  (void)link; (void)address; (void)in; (void)len; (void)timeout; return 0;
}
int pbs_worker_link_scratch(pbs_worker_link *link, uint64_t *address) {
  (void)link; assert(detaches == 1); *address = PRIVATE_SCRATCH;
  return fail_scratch ? -1 : 0;
}
int pbs_worker_link_exit(pbs_worker_link *link) { (void)link; ++exits; return 0; }
void pbs_worker_link_close(pbs_worker_link *link) { (void)link; }

static const pbs_ps4_firmware fw672 = {
    .version=0x06720001u,
    .layout_variant=PBS_PS4_LAYOUT_672,
    .worker_caps=PBS_PS4_WORKER_MMAP,
};
static const pbs_ps4_firmware fwexec = {
    .version=0x11008001u,
    .layout_variant=PBS_PS4_LAYOUT_GENERIC,
    .worker_caps=PBS_PS4_WORKER_CAVE_EXEC,
};
static const pbs_ps4_firmware *fw_override;

static void run(int expected, int worker_expected) {
  creates = detaches = ends = opens = exits = calls = munmaps = 0;
  pbs_inject_t ctx = {.pid=47, .attached=1, .scratch=SCRATCH, .scratch_len=4096,
                      .firmware=fw_override ? fw_override
                                            : pbs_ps4_firmware_find(0x11008001)};
  FILE *log = tmpfile(); assert(log);
  int boot_rc = pbs_ps4_worker_boot(&ctx, log);
  if (boot_rc != expected) {
    rewind(log);
    char line[512];
    while (fgets(line, sizeof line, log)) fputs(line, stderr);
  }
  assert(boot_rc == expected);
  assert(ctx.worker == worker_expected);
  if (!expected) {
    assert(ctx.scratch == PRIVATE_SCRATCH && ctx.scratch_len == 4096 && !ctx.attached);
    assert(detaches == 1 && call_hook && read_hook && write_hook);
    assert(call_hook(0x123, (uint64_t[6]){0}) == 7);
    /* A second bootstrap must not allocate a second worker or listener. */
    ctx.attached = 1;
    assert(pbs_ps4_worker_boot(&ctx, log) < 0 && opens == 1);
    ctx.attached = 0;
  }
  assert(!pbs_ps4_worker_shutdown());
  assert(exits == worker_expected && !call_hook && !read_hook && !write_hook);
  assert(!pbs_ps4_worker_shutdown() && exits == worker_expected);
  fclose(log);
}
int main(void) {
  fw_override=&fwexec; expect_exec=1; fake_elf=1; run(0,1);
  fw_override=NULL; expect_exec=0; fake_elf=0;
  run(0,1);
  no_cave=1; run(-1,0); no_cave=0;
  fw_override=&fw672; expect_mmap=1; run(0,1);
  fail_mprotect=1; run(-1,0); assert(munmaps==1);
  fail_mprotect=2; run(-1,0); assert(munmaps==1);
  fail_mprotect=0;
  fail_create=1; run(-1,0); assert(munmaps==0);
  fail_create=0;
  fw_override=NULL; expect_mmap=0;
  no_export=1; run(-1,0); no_export=0;
  fail_create=1; run(-1,0); fail_create=0;
  fail_accept=1; run(-1,0); fail_accept=0;
  fail_thread_read=1; run(-1,1); fail_thread_read=0;
  fail_detach=1; run(-1,1); fail_detach=0;
  fail_scratch=1; run(-1,1); fail_scratch=0;
  puts("Worker bootstrap: SIMD-safe pthread output, detach, private scratch, failure ownership, duplicate refusal, shutdown verified");
  return 0;
}
