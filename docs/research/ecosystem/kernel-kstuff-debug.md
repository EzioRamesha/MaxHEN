# Kernel, Kstuff, Jailbreak, `elfldr` & Debuggers (Source-Level Reference)

---

## 1. `EchoStretch/kstuff-lite` & `drakmor/kstuff-lite`
- **Kekcalls (`uelf/kekcall.c`):**
  - `KEKCALL_GETPPID = 0x000000027`, `READ_DR = 0x100000027`, `WRITE_DR = 0x200000027`, `RDMSR = 0x300000027`, `REMOTE_SYSCALL = 0x500000027`, `CHECK = 0xffffffff00000027`.
  - `nr == 6` copies `shared_area` metrics (`KSTUFF_OBS=1`); `nr == 7` runs `control_ppr_plaintext_request`.
  - **Key safety difference (`EchoStretch`):** `getppid` kekcall reads saved args directly from `td_frame` (`kpeek64_checked(regs[RDI] + td_frame, &frame)` + `copy_from_kernel`) instead of fragile kernel-stack-stash offsets; gates `nmount`/`unmount` via `current_fpkg_syscall_scope()`.
- **Kernel offsets & hot-path caching (`uelf/utils.c`, `uelf/syscall_fixes.c`, `uelf/fself.c`):**
  - `GDT(i)` stride `0x68`, `TSS(i)` stride `0x68`, `PCPU(i, fwver)` stride `0x980` (`>= 0x700`) else `0x900`.
  - `proc + 0xbc` (`p_pid`), `proc + 0x200` (`vmspace`); `vmspace_pmap_offset`: `0x2C0` (`<=1.02`), `0x2E0` (`<6.00`), `0x2E8` (`>=6.00`).
  - `fix_app_wire_flag`: sets bit `0x100` on `appinfo + wire_flag_offset` for `/app0/eboot.bin` (`imgp + 0x78`).
  - `kernel_mapping_cache`: caches up to 2 physical segments for page-crossing structs using `__ATOMIC_RELEASE`/`__ATOMIC_ACQUIRE`; keeps direct-map PTEs **non-global** to prevent stale TLB translations.
  - `SELF_BLOCK_SIZE = 16384`; coalesces contiguous `src`/`dst` runs; checked stack helpers + `dbgregs` rollback on failure.
- **SBL crypto guards (`drakmor/kstuff-lite` `uelf/fpkg.c`):**
  - Fake key handle: `0x13374100 | (uint8_t)(idx + 1)`.
  - Chained message walk: `regs[RBX]` (`FW >= 0x800`) or `regs[R14]` (`< 0x800`), `next_msg` at `msg + 320`.
  - **Partial-emulation guard:** if `emulated < total`, refuses partial execution (`total_status = -1`). Lazy `uelf_fpu_enter()`/`uelf_fpu_exit()` only when fake message matches.

---

## 2. `sunnyqeen/autokstuff` & `Soonniicc/kstuff-a53`
- **FW 8.40+ Physical-Mapping Hook Eviction (`smp/sm_kstuff.c`):**
  - Hook writes on FW 8.40+ use the physical mapping and do **not** dirty the executable's file-backed VM page. Pageout can reload original signed instructions over the hook unless `SYS_mlock` (`0x4000`-aligned, overflow-checked) is called first.
- **`sysentvec + 14` Toggle (`kstuff_toggle.c`):**
  - Sentinels: `0xdeb7` = **enabled**, `0xffff` = **disabled**. Always validate current `uint16_t` is `0xdeb7` or `0xffff` before writing.
  - Offsets relative to `KERNEL_ADDRESS_DATA_BASE`:
    - `3.00–3.21`: `0xca0cd8` / `0xca0e50`
    - `4.00–4.51`: `0xd11bb8` / `0xd11d30`
    - `5.00–5.50`: `0xe00be8` / `0xe00d60`
    - `6.00–6.50`: `0xe210a8` / `0xe21220`
    - `7.00–7.01`: `0xe21ab8` / `0xe21c30`; `7.20–7.61`: `0xe21b78` / `0xe21cf0`
    - `8.00–8.60`: `0xe21ca8` / `0xe21e20`
    - `9.00–9.60`: `0xdba648` / `0xdba7c0`
    - `10.00–10.60`: `0xdba6d8` / `0xdba850`
    - `11.00–11.20`: `0xdcbc78` / `0xdcbdf0`; `11.40–11.60`: `0xdcbc98` / `0xdcbe10`
    - `12.00–12.70`: `0xdcc978` / `0xdccaf0`
    - `13.00–13.20`: `0xddd8b8` / `0xddda30`; `13.40–13.60`: `0xddd8f8` / `0xddda70`
    - `14.00–14.23`: `0xdeddb8` / `0xdedf48`
- **`/dev/nsfsctl` Redirects (`autokstuff/main.c`):**
  - `NSFS_IOCTL_CREATE_REDIRECT = 0xC0406E00UL`, `NSFS_IOCTL_DELETE_REDIRECT = 0xC0406E01UL` (`0x40`-byte structs). Max recursion depth `64`; rollback with `DELETE_REDIRECT` on `remember_mount` failure.
- **`kstuff-a53` (`backpork.c`):**
  - `flock(LOCK_EX | LOCK_NB)` singleton lockfile + `kqueue()` `EVFILT_PROC` (`NOTE_FORK | NOTE_EXEC | NOTE_TRACK | NOTE_EXIT`) on `SceSysCore.elf`.
  - Rest-mode rearm guard: atomic `bp_resume_generation`; defer `kqueue` rearm until zero active `unionfs` `mount_path` slots remain.

---

## 3. `Pharaoh2k/ps5debug-NG`
- **`0xFF` Address R/W Bug (`write_policy.h`, `sys_proc_rw.c`, `kern_rw_fast.c`):**
  - Both `mdbg` (`syscall 573`) and pipe/`IPV6_2292PKTOPTIONS` (`syscall 0x69`) fail when `(addr & 0xFF) == 0xFF`.
  - Fix: shift back 1 byte (`addr - 1`, `len + 1`), read/preserve leading byte, write `prefixed`, and readback-verify under mutex. Tag hot kernel R/W helpers `__attribute__((target("no-avx")))`.
- **`syscall 573` (`mdbg`):**
  - Scoped `ucred + 0x58` = `0x4800000000000006ULL` (`kCoredumpAuth`), `cmd = {1, 0x12 (read) | 0x13 (write)}`, `args = {pid, addr, data, len}`, unconditionally restore `saved_authid`.
- **Kernel `dbreg` & Sentinel `vm_pmap` Discovery:**
  - `struct dbreg` is `0xB8` bytes (`kthread + 0x3f8` `td_pcb`, `pcb + 0x78..0xa0` DR0–3,6,7, `pcb + 0x148` `kfpu_addr` `0x340`B, `kthread + 0x460` `td_frame` `0x110`B). Exclude FW `7.00`/`7.01`.
  - `proc_ptwalk.c`: self-discovers `vmspace->vm_pmap` by scanning `0x100..0x400` step 8 until `dmap = pml4_va - cr3` resolves volatile sentinel `0x5E7C0DE5E7C0DE71ULL`.

---

## 4. `ps5-payload-dev/elfldr`, `klogsrv`, `ps5-unified-autoloader` & `PS5-Lapy-JB-Daemon`
- **`elfldr` (`elfldr.c`, `pt.c`, `selfldr.c`, `socksrv.c`):**
  - `main_offset = (fw < 0x14000000) ? 58 : 63`.
  - `sceLibcHeapSize = -1` via `sceProcParam+56 -> sceLibcParam+16`.
  - Remote FD dup: syscall `0x25b` (`rdup`); budget: syscall `0x23b` (`sys_budget_set(0)`).
  - `pt_syscall`: executes at `pt_resolve(pid, "HoLVWNanBBc") + 0xa` and single-steps until `rsp > bak_rsp`.
  - `pt.c` scopes `authid = 0x4800000000010003ULL` strictly around `SYS_ptrace`.
- **`klogsrv` (`main.c`):**
  - Opens `/dev/klog` lazily **only** while >= 1 TCP client (`:3232`) is connected; `select()` 10 ms multiplex.
- **`ps5-unified-autoloader` (`app_killer.c`):**
  - `SceNKWebProcess` (`webkit`): do **not** `SIGKILL` (avoids OS error dialog); load `/system_ex/common_ex/lib/libSceShellUIUtil.sprx` and call `sceShellUIUtilLaunchByUri("pshomeui:navigateToHome?bootCondition=psButton")`.
  - `NPXS40140` (`bdjb`): `sceLncUtilSuspendApp` -> `sleep(2)` -> `SIGKILL` `SceDiscPlayer` -> `sleep(1)` -> `sceLncUtilKillApp`.
- **`PS5-Lapy-JB-Daemon` (`main.cpp`):**
  - Polls `/mnt/sandbox/<dir>/download0/etahen_jailbreak` every 250 ms, parses `{"PID":"<int>"}`, escalates `ucred` (`uid=0`, `caps=0xffffffffffffffff`, `authid=0x4801000000000013`, `cr_sceAttr[0]=0x80` @ `0x83`, `rootdir=jaildir=rootvnode`), and `unlink`s trigger file.
