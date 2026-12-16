# MaxHEN Hardening Audit: Kernel Panics, Crashes, Data Corruption & Pre-Panic Capture

**Date:** 2026-12-16  
**Baseline Audited:** `third_party/MaxHEN` at `v1.0.145` (commit `ad5d8590`, branch `feat/ps4-support`)  
**Prior Audit Referenced:** `docs/research/2026-12-14-prevent-data-corruption.md`

---

## 1. Executive Summary

Between `v1.0.131` and `v1.0.145`, MaxHEN closed a major share of the durability gaps identified in the 2026-12-14 audit:

- **Already shipped in `v1.0.145`:**
  - Shared `write_file_atomic()` with unique temp file, `fsync(fd)`, checked `close()`, `rename()`, and parent-directory `fsync()` (`source/libmax_platform/source/fs.c:35-107`).
  - Atomic persistence and `g_vault_mu` serialization for `playtime.cfg` and `profiles/<TID>.cfg` (`source/daemon/source/game_profiles.cpp:57, 104, 289, 414`).
  - Staged `.stage` extraction with USTAR header checksum and EOF trailer verification in `SaveDataStore::extract_tar()`, plus per-file `.maxtmp` + `fsync` + `rename` + `n < 0` read-error checks in `copy_dir_recursive_buf()` (`source/daemon/source/save_data_store.cpp:262-295, 618-763`).
  - `.part` staging and `ftruncate(ufd, 0)` on `offset == 0` in `POST /api/fs/upload_chunk` (`source/daemon/source/http_routes_fs.cpp:219-233`).
  - Streaming resumable Google Drive uploads removing the 4 MiB RAM cap (`v1.0.141`).
  - NTFS `unmount_all()`, `ntfs_sync()` error checks, and partial-file `ntfs_unlink()` on write failure in `daemon_ntfs.cpp` (`source/daemon/source/daemon_ntfs.cpp:290-300, 338-341`), wired into normal shutdown (`main.cpp:337`), `perform_clean_poweroff()` with a 10s `sceKernelPowerOff` grace window (`main.cpp:355-372`), and Rest Mode standby (`daemon_resume.cpp:81`).
  - Reference-counted `max_ptrace_auth_acquire()`/`release()` (`source/libmax_proc/source/ucred.cpp:23-46`) and red-zone-safe `pt_private_entry_rsp()` + `fpreg` preservation (`source/libmax_elfldr/source/pt.c:49-52, 244-450`).

- **Biggest remaining gaps in `v1.0.145`:**
  1. **Kernel-panic & memory-corruption races:** Unsynchronized live code patching of `SceShellCore` (`kill(SIGSTOP)` without waiting) and BC games (14-byte live jump overwrite with no stop at all); unpinned DMAP physical-memory writes (`max_proc_copyin` every 200ms in `freeze_worker`) and cached physical addresses (`AgcSource` at 30 Hz) across process exit; unserialized `ucred + 0x58` `authid` mutation in `AppInstAuthGuard` racing `max_ptrace_auth_acquire()`; unbounded `ptrace` step loops and unsafe error-detach in `pt.c`/`injector.c`; zero monitoring of `SceShellCore` CPU page-table exhaustion (~8192 limit).
  2. **ShellUI & daemon crash vectors:** Synchronous filesystem I/O (`/user/data/MaxHEN/tmp/vr_active`) and heavy telemetry syscalls running directly on `SceShellUI`'s `OnRender_Hook` UI thread; background-thread Mono JIT + detour fallback; zero ShellUI fault isolation or crash-loop circuit breaker; HTTP `accept()` loop falling back to inline `handle_client()` under thread pressure.
  3. **Remaining data corruption vectors:** `third_party/ntfs/ntfs_write.c` still wipes `$LogFile` without `VOLUME_IS_DIRTY` bracketing and ignores all `bdev_flush()` return values; 12+ remaining `O_TRUNC` / `fopen("w")` / un-fsynced writers (`FsTaskQueue::copy_file`, `/api/fs/write`, `stream_upload_to_file`, `file_copy_utils.cpp`, `archive_tar`, `write_crash_file`, `hero_theme.cfg`, `now_playing`, ShellUI configs); uncoupled `savedata` + `savedata_meta` vault copies; unquiesced writers on Rest Mode and emergency poweroff/reboot.
  4. **Pre-panic & crash capture blind spots:** `write_crash_file()` omits `fsync(fd)` and parent-dir `fsync()`; `KlogRingAnalyzer` misses markers split across `read()` chunk boundaries and omits OOM/USB/CAM/GPU/thermal/watchdog signatures; fatal signal handlers lack `SA_SIGINFO`, `sigaltstack(2)`, `fsync(g_crash_fd)`, and strict async-signal-safety; no continuous flight-recorder telemetry survives sudden watchdog shutoffs.

---

## 2. Pillar 1: Avoiding PS5/PS4 Kernel Panics

### 1.1 Unsynchronized Live Code Patching of `SceShellCore` and BC Games
- **`SceShellCore` async `SIGSTOP` race (`source/daemon/source/force_120hz.cpp:542-550`):**
  ```cpp
  (void)kill(pid, SIGSTOP);
  const bool wrote_stub = write_proc_mem(pid, stub_va, stub.data(), stub.size());
  const bool wrote_call =
      wrote_stub && write_proc_mem(pid, call_site, new_call, sizeof(new_call));
  ...
  (void)kill(pid, SIGCONT);
  ```
  POSIX `kill(2)` delivers `SIGSTOP` asynchronously; it does **not** wait until all threads in `SceShellCore` have actually stopped. A `SceShellCore` worker thread can execute across the 5-byte `0xE8 rel32` call instruction while `write_proc_mem()` is mid-write (or before I-cache/instruction-stream serialization), crashing `SceShellCore` and triggering an immediate PS5 kernel panic / hard shutoff.
  - **Also in `force_120hz.cpp:743-750`:** `apply_got_patches()` marks game RelRo/Data GOT pages `PROT_READ | PROT_WRITE | PROT_EXEC` (`kProtRwx`) and never restores `PROT_READ` / `PROT_READ | PROT_WRITE`.
- **Unpaused 14-byte live `.text` overwrite in BC games (`source/libmax_fps/source/fps_bc.cpp:327-346`):**
  `fps_bc.cpp:334-336` writes a 14-byte `FF 25 00 00 00 00 <addr64>` trampoline onto a live running BC game function (`fn`) via `max_proc_copyin()` with **no process stop (`ptrace` attach or `SIGSTOP` + stop-state verification) and no 8-byte atomic CAS**. Any game thread inside the 14-byte prologue during the non-atomic write executes torn instructions and faults.

### 1.2 Lockless DMAP Physical Writes & Cached Physical Addresses Across Process Exit
- **Unpinned physical-page write race (`source/libmax_proc/source/proc_dmap.cpp:68-119`, `source/daemon/source/daemon_mem_scan.cpp:34-41, 62-71`):**
  `proc_dmap.cpp` translates a target process's VA to a physical address by walking `vmspace->pmap` CR3 via `kernel_copyout()`, then performs `kernel_copyin(dmap + phys)` without holding the FreeBSD `pmap` / `vm_map` lock or wiring (`vm_page_wire`) the target physical page.
  When `daemon_mem_scan.cpp:62-71` (`freeze_worker`, ticking every 200ms) calls `max_proc_copyin()` while a game exits or `munmap()`s memory, the physical page can be freed and reallocated to the kernel or another process between `virt2phys()` and `kernel_copyin()`. Writing directly to `dmap + phys` then silently corrupts arbitrary kernel/process RAM, causing delayed, non-deterministic kernel panics.
- **Cached physical addresses in 30 Hz FPS sampler (`source/libmax_fps/source/fps_agc.cpp:105-165`):**
  `AgcSource` caches `ring_size_phys_`, `write_idx_phys_`, and `entries_phys_` across 33ms ticks (`daemon_fps.cpp:33`) and reads them via `max_proc_copyout_phys()` without verifying process generation (`max_proc_generation(pid)`) or re-validating the PTE before reading. If a PID is recycled or its `libSceAgcDriver` ring is unmapped on app exit/suspend, it reads stale physical memory.
- **Recommendation:** Route cross-process **writes** (`daemon_mem_scan`, `target_memory_backends`) through `mdbg_copyin` / `PT_IO` (which hold kernel `vm_map` locks in FreeBSD `proc_rwmem`), or at minimum verify `max_proc_generation(pid)` before and after and stop `freeze_worker` immediately on `BigAppExited` / `SuspendOnGoing`. For `fps_agc.cpp`, invalidate cached physical addresses on process exit, power-state change, or generation mismatch.

### 1.3 Unserialized `ucred + 0x58` (`authid`) Mutation Racing `max_ptrace_auth_acquire()`
- **`source/daemon/source/pkg_installer.cpp:242-263` vs `source/libmax_proc/source/ucred.cpp:23-46`:**
  `AppInstAuthGuard` directly reads and overwrites the daemon's own `ucred + 0x58` with `0x3800000000000010ULL` (`SHELLCORE_AUTH_ID`) and restores `orig_authid` in its destructor **without acquiring `g_ptrace_auth_mutex`**.
  If a Web Studio PKG install runs concurrently with `inject_elf()` (which acquires `PTRACE_AUTHID` via `max_ptrace_auth_acquire()`):
  1. `AppInstAuthGuard` saves `PTRACE_AUTHID` as `orig_authid` and overwrites it with `SHELLCORE_AUTH_ID`, causing active `sys_ptrace()` calls to fail with `EPERM` mid-injection (leaving the target process stopped or corrupted).
  2. When `AppInstAuthGuard` destructs after `max_ptrace_auth_release()`, it overwrites the restored normal authid back to `PTRACE_AUTHID` permanently.
- **Recommendation:** Consolidate all daemon `authid` elevation (`PTRACE_AUTHID`, `SHELLCORE_AUTH_ID`) behind a single serialized scoped guard in `libmax_proc/source/ucred.cpp`.

### 1.4 Unbounded `ptrace` Loops, Unsafe Error-Detach & Kernel-Walk Overhead
- **Unbounded single-step loops & unchecked `waitpid` (`source/libmax_elfldr/source/pt.c:114-124, 284-292, 438-446`):**
  - `pt_step()` calls `waitpid(pid, 0, 0)` without checking `WIFSTOPPED(status)` or `WSTOPSIG(status) == SIGTRAP`.
  - `pt_call()` (`:284`) and `pt_syscall()` (`:438`) loop `while ((uintptr_t)jmp_reg.r_rsp <= entry_rsp)` with **no maximum step limit**; if a remote syscall or function faults or loops, the daemon hangs indefinitely with `SceShellUI` frozen under `ptrace` (triggering system watchdog panic).
- **Unsafe `pt_call2()` failure + `bootstrap` unmap before detach (`source/libmax_elfldr/source/pt.c:361-375`, `source/libNineS/src/injector.c:208-224`):**
  - In `pt_call2()`, if any non-`SIGTRAP` signal arrives while `SceShellUI` is running the stager (e.g. `SIGALRM`/`SIGUSR1` on another thread), `pt_call2()` returns `-1` **without** re-continuing or restoring `bak_reg`.
  - `injector.c:214` then calls `pt_munmap(pid, bootstrap, shellcode_size)` and `pt_detach(pid, 0)` while the tracee's `RIP` may still be inside `bootstrap`, guaranteeing an immediate `SIGSEGV` in `SceShellUI`.
- **Leaked attach on `EINTR` (`source/libmax_elfldr/source/pt.c:83-97`):** If `waitpid()` fails (e.g. `EINTR`), `pt_attach()` returns `-1` without retrying or calling `PT_DETACH`.
- **Uncached `pt_resolve(pid, "HoLVWNanBBc")` (`source/libmax_elfldr/source/pt.c:392`):** Every single `pt_syscall()` (`pt_mmap`, `pt_mprotect`, `pt_msync`, `pt_socket`, etc.) walks kernel dynlib lists via `kernel_dynlib_resolve()` instead of caching the syscall gadget address per attach session — multiplying kernel-RW traffic and `kstuff` contention during injection.
- **Hardcoded `0x4000` unmap size (`source/libNineS/src/injector.c:216`):** `pt_munmap(pid, args, 0x4000)` should use `PAGE_SIZE` (`0x4000` on PS5, `0x1000` on PS4) to match `elfldr.c:379`.

### 1.5 Zero Monitoring of `SceShellCore` CPU Page-Table Exhaustion (~8192 Limit)
- **`source/shellui/src/prx_overlay.cpp:39, 107-117`:** `libkernel_sys.so` exports `get_page_table_stats(int vm, int type, int *total, int *free)`, and `prx_overlay.cpp` already calls it for RAM/VRAM display.
- **The gap:** On PS5, `SceShellCore` and system-wide CPU page tables have a hard ceiling (famously ~8192 entries; exceeding it under `kstuff` + multiple injected payloads/plugins causes instant kernel panic / mid-game freeze). Neither `daemon` nor `shellui` tracks `free` page-table headroom, logs low-watermark warnings, or throttles non-essential background work (plugin launches, ELF injections, memory scans, large `PipeRing` allocations) when free page tables drop below a safe threshold (e.g., `< 10%` or `< 512`).

### 1.6 Incomplete Rest Mode Quiesce & Short Resume Settle Window
- **`source/daemon/source/daemon_resume.cpp:26, 79-83, 101-125`:**
  - Entering `SuspendOnGoing` / `MainOnStandby` unmounts NTFS and calls `::sync()`, but does **not**:
    - Pause or cancel active `FsTaskQueue`, `DlQueue`, `PkgStream`, or `daemon_gdrive` transfers (writing to `/data` or `/mnt/usb0` during suspend risks UFS/exFAT corruption and USB unmount stalls).
    - Pause `daemon_mem_scan` `freeze_worker` or `fps_sampler` (preventing kernel DMAP/kstuff traffic during suspend/resume).
    - Flush `playtime.cfg`.
  - On resume (`ResumePhase::Settling`), `kSettleDelayMs` is only `1000ms` (`:26`), `remote_pkg_http` (`:9080`) and `daemon_klog` (`:3232`) sockets are not rebound if invalidated across suspend, and `daemon_fan` does not immediately re-assert the `/dev/icc_fan` threshold upon returning to `Working`.

---

## 3. Pillar 2: Avoiding ShellUI & Daemon Crashes

### 2.1 Synchronous Filesystem I/O & Heavy Telemetry on `SceShellUI` Main Render Thread
- **`source/shellui/src/prx_overlay.cpp:318-455, 561-583, 593-616`:**
  `OnRender_Hook` runs inside `PUI.Application.Update` on the `SceShellUI` main UI thread:
  - Every 60 frames (~1s), it performs synchronous disk I/O (`::open("/user/data/MaxHEN/tmp/vr_active", O_RDONLY)` + `::read` + `::close` at `:565-571`), calls `music_focus::poll_live_update()` (`:563`), and executes `update_overlay_metrics()` (`:587`), which calls `sceKernelGetCpuUsage()` (up to 4 iterations), `get_page_table_stats()` (3x), `sysctlbyname()` (3x), `max_net_get_ip_address()` (`getifaddrs`/`ioctl`), and 4+ thermal/clock/fan/power syscalls.
  - Every 2 frames (30 Hz), `format_fps_text()` (`:595`) calls `max_fps_read()` or `ioctl(/dev/dce)`.
  - **Hazard:** Any `/user/data` filesystem stall (e.g., during emergency Save Vault backup, PKG copy, or PFS unmount contention) blocks `::open()`/`::read()` on the UI thread, freezing `SceShellUI` frame presentation and risking VSH watchdog termination.
  - **Fix:** Move all telemetry sampling and file polling (`vr_active`, CPU/RAM/GPU/IP/fan/temps) into a dedicated ShellUI background sampler thread publishing into a lock-free double-buffered snapshot (or seqlock like `daemon_fps.cpp:122-128`), so `OnRender_Hook` performs **zero syscalls and zero filesystem I/O**.

### 2.2 Off-Main-Thread Mono JIT & Detour Installation Fallback
- **`source/shellui/src/prx.cpp:1009-1023`:**
  If `PUI.Application.Update` does not tick within `kMainThreadHandoffTimeoutMs` (5000ms — common when ShellUI is backgrounded behind a running game), `prx.cpp:1012` falls back to `run_deferred_shellui_init("inject worker fallback")` on the **background inject worker thread**, invoking `mono_compile_method()`, installing detours onto live Mono JIT code, and calling `shellui_poll_home_reload()` off the PUI main thread.
  - **Fix:** Instead of falling back to unsafe off-thread Mono mutations after 5s, keep waiting passively for the first `PUI.Application.Update` tick (publishing a "deferred until Home" state) or only perform non-Mono setup on the worker thread.

### 2.3 Missing ShellUI Fault Isolation & Crash-Loop Circuit Breaker
- **`source/shellui/src/prx.cpp:931-935` & `source/daemon/source/daemon_inject.cpp:294-300`:**
  `prx.cpp:931` explicitly notes that no signal handler is installed inside `SceShellUI`. If a hook or Mono mismatch causes `SceShellUI` to crash shortly after injection, `SceSysCore` respawns `SceShellUI` and `daemon_inject.cpp` re-injects automatically (`kRestRetryMax = 4` per `NOTE_EXEC`, unbounded across respawns), causing an infinite ShellUI crash loop.
  - **Fix:**
    1. In `daemon_inject.cpp`, track `(shellui_crash_count, last_inject_ts)` in a persistent marker (`/data/MaxHEN/tmp/shellui_boot_guard`). If `SceShellUI` exits within 15s of injection **twice in a row**, automatically trip a **Safe Mode circuit breaker** (skip Toolbox injection + notify the user that ShellUI Safe Mode engaged) so the console remains usable.
    2. In `prx.cpp`, install a chained `SA_SIGINFO | SA_ONSTACK` fault handler that records `(sig, si_addr, RIP, module_base_offset)` to `/user/data/MaxHEN/ShellUI_crash.log` (with `fsync`) before chaining to the original Mono/VSH handler.

### 2.4 Daemon HTTP Accept-Thread Blocking & Detached Lifecycle Threads
- **Inline `handle_client()` on `accept()` thread (`source/daemon/source/remote_pkg_http.cpp:1745-1751`):**
  If `pthread_create()` fails under thread/memory pressure, `server_loop()` executes `handle_client(cfd)` directly on the accept loop thread. A slow upload or hung client stalls the entire Web Studio server — including `/api/system/emergency_poweroff`! Return HTTP `503 Service Unavailable` and close `cfd` instead.
- **Unjoined detached background threads (`remote_pkg_http.cpp:1712-1723`, `daemon_mem_scan.cpp:78`, `http_routes_pkg.cpp:291`):**
  These threads are detached and never joined in `cmd_shutdown_max_stack()` (`daemon_fs.cpp:323-338`), risking use-after-free or torn I/O during stack shutdown.

---

## 4. Pillar 3: Eliminating Remaining Data Corruption Risks

### 3.1 Userspace NTFS Driver Still Lacks `VOLUME_IS_DIRTY` & Flush Error Propagation
- **`third_party/ntfs/ntfs_write.c:2652-2699` (`prepare_locked`):**
  While `daemon_ntfs.cpp` was hardened in `v1.0.131..v1.0.134`, `third_party/ntfs/ntfs_write.c` was **not** updated:
  1. `prepare_locked()` (`:2669-2685`) still overwrites `$LogFile` with `0xFF` **without** setting `VOLUME_IS_DIRTY` (`0x0001`) in `$Volume`'s `$VOLUME_INFORMATION` attribute before mutations (and clearing it only on clean `ntfs_umount()`). A kernel panic or USB pull mid-write leaves `$Volume` falsely clean, preventing Windows from running `chkdsk`.
  2. Every `bdev_flush(v->dev)` call (`ntfs_write.c:2262, 2264, 2388, 2543, 2555, 2557, 2697`) still ignores its `int` return value (`-1` on `fsync` / `EIO` failure), allowing subsequent writes to continue corrupting a failing/disconnected USB drive.

### 3.2 Complete Audit of Remaining Non-Atomic / Un-fsynced Writers in `v1.0.145`

| Subsystem / File | Location | Current Behavior | Remaining Hazard |
|---|---|---|---|
| **Web Studio File Copy (`FsTaskQueue`)** | `source/daemon/source/fs_task_queue.cpp:291, 307-331, 417-420` | Opens live `dst` with `O_TRUNC`; skips `fsync` when `src_size < kCopyBufBytes`; `unlink(dst)` on cancel/error | Cancelling or failing an overwrite **destroys the pre-existing destination**; small copied files lack `fsync` |
| **Web Studio `/api/fs/write`** | `source/daemon/source/http_routes_fs.cpp:308-311` | Direct `O_TRUNC`, no `fsync`, no `statvfs` check | Editing any config/JSON via Web Studio risks 0-byte truncation on panic/ENOSPC |
| **Web Studio Stream Upload & HTTP DL** | `source/daemon/source/remote_pkg_http.cpp:394, 426, 1360, 1388-1391` | Opens live `dest` with `O_TRUNC`, no `fsync`, unlinks live `dest` on failure | Interrupted upload/download destroys prior file and leaves un-synced blocks |
| **IPC `BREW_COPY_*` (`copy_file`)** | `source/daemon/source/file_copy_utils.cpp:53-76` | `fopen(destination, "wb")`, 1 KiB buffer, no `fsync`, no `.tmp` staging | Truncates live destination; leaves corrupt partial file on I/O error |
| **Save TAR Archiver** | `source/daemon/source/save_data_store.cpp:603-615` | `O_TRUNC`, no `fsync(out_fd)`, unchecked `::close(out_fd)` | Truncated/un-flushed TAR uploaded or stored as backup |
| **Crash Blackbox Writer** | `source/daemon/source/daemon_klog.cpp:58-70` | `O_TRUNC`, no `fsync(fd)`, no parent-dir `fsync` | Pre-panic crash log lost or 0-byte after sudden power cut |
| **Settings Persistence** | `source/libmax_settings/source/settings.cpp:1126` | Temp + `fsync(fd)` + `rename()`, **missing parent-dir `fsync()`** | Directory entry for `config.ini` not durable under UFS2 Soft Updates |
| **Hero Theme & Now Playing** | `source/daemon/source/http_routes_system.cpp:1132`; `remote_pkg_http.cpp:1543-1550, 1579-1588` | Direct `fopen("w")` / un-fsynced `.tmp` / `O_TRUNC` | Corrupt or 0-byte UI metadata files after panic |
| **ShellUI Config/List Writers** | `source/shellui/src/onpress_payloads.cpp:133`; `onpress_network.cpp:45`; `home_folders_scripts.cpp:4691` | Direct `O_TRUNC` / `std::ofstream(trunc)` / `fopen("w")` | Autoload list, network config, and folder handles vulnerable to truncation |

*Note:* All small config/text writers above can be switched in 1–3 lines to the existing `write_file_atomic()` in `source/libmax_platform/source/fs.c:35-107`.

### 3.3 Uncoupled Multi-Directory Save Vault Sync & Missing Directory Swap
- **`source/daemon/source/save_data_store.cpp:504-530, 551-559`:**
  Although individual files inside `copy_dir_recursive_buf()` now use `.maxtmp` + `fsync` + `rename`, `sync_title_to_vault()` and `sync_all_to_vault()` still copy `savedata` and `savedata_meta` in two separate passes directly into `vault_sd` and `vault_md` (and `save_data_store.cpp:516` still discards `(void)copy_dir_recursive(live_md, usb_base + "/" + pair.meta_sub)`):
  - A panic mid-sync (especially during `main.cpp:179` emergency backup!) leaves a **torn mix of old and new files** across `savedata` and `savedata_meta`.
  - Files deleted in a newer save remain as stale orphans in the vault, which can corrupt multi-slot saves on restore.
  - **Fix:** Stage the entire `<tid>` pair (`savedata` + `savedata_meta`) into `<vault_base>.stage.<pid>.<seq>`, `fsync` all files & dirs, and perform an atomic `<vault_base> -> .old` / `.stage -> <vault_base>` swap with startup recovery (identical to `extract_tar()`). Also check `statvfs()` free space before mirroring to `/mnt/usb0` (exFAT has no journaling; hitting `ENOSPC` mid-copy leaves dirty clusters).

### 3.4 Unquiesced Writers on Emergency Poweroff / Reboot & Stack Shutdown
- **`source/daemon/source/http_routes_system.cpp:1754-1793` & `source/daemon/source/daemon_fs.cpp:311-361`:**
  `/api/system/emergency_poweroff` and `/api/system/emergency_reboot` do not cancel active `FsTaskQueue` / `DlQueue` / `PkgStream` / `GDrive` writers before calling `perform_clean_poweroff()` or `SYS_reboot`. Likewise, `cmd_shutdown_max_stack()` does not call `ntfs_mgr::unmount_all()` or flush active playtime internally (relying only on `main.cpp:337`).

---

## 5. Pillar 4: Pre-Panic / Crash Capture & Early Warning

### 4.1 Crash Blackbox Durability & Collision Risks
- **`source/daemon/source/daemon_klog.cpp:50-72` (`write_crash_file`):**
  1. Missing `::fsync(fd)` and parent-dir `fsync` before returning — on FreeBSD UFS2 Soft Updates, a crash log written right before a kernel panic or watchdog power-cut is often still in the buffer cache and lost on reboot.
  2. Filename `crash_%lld.log` uses 1-second resolution (`std::time(nullptr)`), overwriting an earlier snapshot if two triggers fire within the same second. Add a monotonic sequence suffix (`crash_<ts>_<seq>.log`) and write via `write_file_atomic()`.
  3. Add a bounded retention sweep (e.g., keep newest 20 crash logs) so repeated crashes cannot fill `/data`.

### 4.2 `KlogRingAnalyzer` Chunk-Boundary Blind Spot & Missing Pre-Panic Signatures
- **`source/daemon/source/klog_ring_analyzer.cpp:27-41, 65-77, 100-126`:**
  1. **Chunk-boundary splits:** `detect_crash_reason(chunk)` and `count_unmount_markers(chunk)` inspect only the current `read(kfd, buf, 4096)` slice. Any marker straddling two `read()` calls is silently missed. Maintain a line buffer (or 128-byte tail overlap from the prior chunk) before matching.
  2. **Missing early-warning / pre-panic signatures:** Currently only matches `kernel panic`, `page fault`, `Fatal trap`, `Fatal error`, `SIGSEGV`, and 3 PFS unmount strings. Add tiered detection for:
     - **Memory / Page-Table Pressure (Warn):** `kmem_malloc`, `uma_zalloc`, `Out of memory`, `vm_page`, `ENOMEM`, `MAP_FAILED`, `page table`.
     - **Storage / USB / PFS Stalls (Warn → Emergency):** `CAM status`, `umass`, `da0:`, `EIO`, `vnode`, `pfs_read`, `exfat`, `unmount failed`.
     - **GPU / Audio / Watchdog / Thermal (Critical):** `ring timeout`, `GPU hang`, `amdkfd`, `watchdog`, `overheat`, `thermal shutdown`, `SceShellCore` crash/exit.

### 4.3 Signal Handler Async-Signal-Safety, `SA_SIGINFO` & `sigaltstack(2)`
- **`source/daemon/source/main.cpp:125-135, 212-224`, `source/bootstrapper/source/faulthandler.c:33-61`, `source/libmax_platform/source/log.c:503-525`:**
  1. `max_log_emergency()` calls `format_record()` (`snprintf`/`vsnprintf`) and `klog_printf()` inside a signal handler — both are outside POSIX.1-2017 `signal-safety(7)` async-signal-safe functions and can deadlock or corrupt heap/locale state during a crash. Furthermore, `max_log_emergency()` never calls `fsync(g_crash_fd)`.
  2. Neither `daemon` nor `bootstrapper` registers an alternate signal stack (`sigaltstack(2)` + `SA_ONSTACK`), so a stack-overflow `SIGSEGV` immediately double-faults with zero crash log.
  3. Neither uses `SA_SIGINFO`, losing the faulting address (`si_addr`), signal code (`si_code`), and x86-64 `ucontext_t` (`RIP`, `RSP`, `RBP`, `CR2`/error code).

### 4.4 Continuous Pre-Panic "Flight Recorder" Telemetry
- When a sudden hardware freeze or watchdog shutoff occurs, the kernel stops scheduling userland before `/dev/klog` can be read or written.
- **High-leverage addition:** Add a lightweight **pre-panic flight recorder** on the existing housekeeping reactor (`daemon_housekeeping.hpp`) that:
  1. Maintains a small fixed-size breadcrumb file (`/data/MaxHEN/last_flight.json`, updated every 30s or on state transitions via `write_file_atomic()` — or written to an unbuffered pre-allocated ring slot with `fdatasync`) recording: active title ID, CPU/SoC/SSD temps, `get_page_table_stats` RAM/VRAM/PT free counts, active MaxHEN subsystem operation (`ptrace`, `120hz`, `ntfs`, `pkg`, `vault`), and uptime.
  2. Optionally streams structured heartbeats + klog lines over **UDP broadcast / syslog** (`:3233`) so a PC/phone on LAN retains the exact final milliseconds before a sudden kernel panic even if the PS5 loses power before SSD flush.

---

## 6. Prioritized Hardening Roadmap (P0 / P1 / P2)

| Priority | Item | Pillar | Impact | Effort | Target Module / Seam |
|---|---|---|---|---|---|
| **P0** | Serialize all daemon `authid` mutations (`AppInstAuthGuard` + `max_ptrace_auth_*`) under one scoped mutex | P1 (Panic) | High | Low (0.5d) | `source/libmax_proc/source/ucred.cpp`, `source/daemon/source/pkg_installer.cpp:242` |
| **P0** | Add `VOLUME_IS_DIRTY` bracketing & propagate all `bdev_flush()` errors in NTFS write driver | P3 (Corruption) | Critical | Medium (1–2d) | `third_party/ntfs/ntfs_write.c:2262, 2543, 2652-2699` |
| **P0** | Fix `write_crash_file()` durability (`write_file_atomic` / `fsync` + seq suffix) & line-buffered `KlogRingAnalyzer` with expanded pre-panic markers | P4 (Capture) | High | Low (0.5–1d) | `source/daemon/source/daemon_klog.cpp:50`, `klog_ring_analyzer.cpp:27-126` |
| **P0** | Harden `pt.c` & `injector.c`: step-count cap, `WIFSTOPPED`/`SIGTRAP` loop in `pt_call2`, restore `bak_reg` before detach, never unmap `bootstrap` while `RIP` is inside it, cache `HoLVWNanBBc` | P1 (Panic) / P2 (Crash) | Critical | Medium (1–2d) | `source/libmax_elfldr/source/pt.c`, `source/libNineS/src/injector.c` |
| **P0** | Stop live-code races in `force_120hz.cpp` (`SceShellCore` stop verification) and `fps_bc.cpp` (pause/atomic patch instead of unpaused 14-byte live write) | P1 (Panic) | Critical | Medium (1–2d) | `source/daemon/source/force_120hz.cpp:542, 747`, `source/libmax_fps/source/fps_bc.cpp:327` |
| **P1** | Stage `FsTaskQueue::copy_file`, `stream_upload_to_file`, and `file_copy_utils.cpp` to `.tmp` + `fsync` (all sizes) + `rename`; switch remaining 6 config writers to `write_file_atomic()` | P3 (Corruption) | High | Low (1d) | `fs_task_queue.cpp:291`, `http_routes_fs.cpp:308`, `remote_pkg_http.cpp:394, 1360, 1543`, `file_copy_utils.cpp:53`, `settings.cpp:1126`, ShellUI writers |
| **P1** | Atomic sibling-directory swap for coupled `savedata` + `savedata_meta` vault sync + `statvfs` USB guard | P3 (Corruption) | High | Medium (1–2d) | `source/daemon/source/save_data_store.cpp:504-559, 603` |
| **P1** | Move ShellUI overlay telemetry & `/user/data/MaxHEN/tmp/vr_active` polling off `OnRender_Hook` onto a background sampler thread | P2 (Crash) | High | Medium (1–2d) | `source/shellui/src/prx_overlay.cpp:318-455, 561-616` |
| **P1** | Add ShellUI crash-loop Safe Mode circuit breaker (`daemon_inject.cpp`) + chained `SA_SIGINFO` ShellUI crash logger | P2 (Crash) / P4 (Capture) | High | Medium (1d) | `source/daemon/source/daemon_inject.cpp`, `source/shellui/src/prx.cpp:931` |
| **P1** | Full Rest Mode & emergency-shutdown quiesce (cancel FS/DL/PKG/GDrive tasks, pause `freeze_worker`/`fps_sampler`, flush `playtime.cfg`, extend resume settle & rebind `:9080`/`:3232`, re-assert fan) | P1 (Panic) / P3 (Corruption) | High | Medium (1–2d) | `daemon_resume.cpp`, `http_routes_system.cpp:1754-1793`, `daemon_fs.cpp:311` |
| **P1** | Route `daemon_mem_scan` writes through `mdbg_copyin` (or generation-checked lock) & invalidate `AgcSource` physical cache on PID generation change/exit | P1 (Panic) | High | Low–Med (1d) | `daemon_mem_scan.cpp:34-41`, `source/libmax_fps/source/fps_agc.cpp:105-165` |
| **P2** | Monitor `get_page_table_stats()` in daemon housekeeping; warn + throttle plugins/scans when `SceShellCore` CPU page-table free count drops low | P1 (Panic) / P4 (Capture) | High | Medium (1–2d) | `source/daemon/source/daemon_housekeeping.hpp` (new PT monitor) |
| **P2** | Upgrade daemon & bootstrapper signal handlers to `SA_SIGINFO | SA_ONSTACK` (`sigaltstack`), pure async-signal-safe formatter, and `fsync(g_crash_fd)` | P4 (Capture) | Medium | Low (1d) | `main.cpp:125, 212`, `faulthandler.c:33`, `libmax_platform/source/log.c:503` |
| **P2** | Eliminate `remote_pkg_http.cpp:1748` inline accept-thread fallback (return `503`) and join detached startup/freeze threads on shutdown | P2 (Crash) | Medium | Low (0.5d) | `remote_pkg_http.cpp:1712, 1745`, `daemon_mem_scan.cpp:78` |
| **P2** | Add pre-panic flight-recorder breadcrumb (`last_flight.json`) + optional UDP klog/telemetry stream (`:3233`) for surviving sudden watchdog shutoffs | P4 (Capture) | Medium | Medium (1–2d) | `source/daemon/source/daemon_klog.cpp`, `daemon_housekeeping.hpp` |

---

## 7. Primary References

- **MaxHEN Repository (`third_party/MaxHEN` at `v1.0.145`, commit `ad5d8590`):**
  - `source/libmax_elfldr/source/pt.c` (`L49-52, L80-124, L244-450`), `source/libmax_elfldr/source/elfldr.c` (`L372-461`)
  - `source/libNineS/src/injector.c` (`L163-236`)
  - `source/libmax_proc/source/ucred.cpp` (`L19-57`), `source/libmax_proc/source/proc_dmap.cpp` (`L31-166`)
  - `source/libmax_fps/source/fps_agc.cpp` (`L90-170`), `source/libmax_fps/source/fps_bc.cpp` (`L285-355`)
  - `source/daemon/source/force_120hz.cpp` (`L375-572, L743-750`)
  - `source/daemon/source/pkg_installer.cpp` (`L242-263`)
  - `source/daemon/source/daemon_mem_scan.cpp` (`L34-82`)
  - `source/daemon/source/daemon_resume.cpp` (`L24-126`), `source/daemon/source/daemon_power_state.cpp` (`L17-88`)
  - `source/daemon/source/daemon_klog.cpp` (`L50-72, L148-174`), `source/daemon/source/klog_ring_analyzer.cpp` (`L27-141`)
  - `source/daemon/source/main.cpp` (`L125-224, L336-372`), `source/daemon/source/daemon_fs.cpp` (`L311-361`)
  - `source/daemon/source/save_data_store.cpp` (`L262-295, L504-559, L601-700`)
  - `source/daemon/source/fs_task_queue.cpp` (`L278-425`), `source/daemon/source/file_copy_utils.cpp` (`L45-77`)
  - `source/daemon/source/http_routes_fs.cpp` (`L186-238, L297-314`), `source/daemon/source/http_routes_system.cpp` (`L1132, L1754-1793`), `source/daemon/source/remote_pkg_http.cpp` (`L394-430, L1358-1394, L1542-1597, L1711-1755`)
  - `source/libmax_platform/source/fs.c` (`L35-107`), `source/libmax_platform/source/log.c` (`L503-525`), `source/libmax_settings/source/settings.cpp` (`L1099-1127`)
  - `source/shellui/src/prx.cpp` (`L710-724, L931-937, L1009-1023`), `source/shellui/src/prx_overlay.cpp` (`L39, L107-140, L318-455, L560-618`), `source/shellui/src/hook_functions.cpp` (`L124-150`)
  - `source/bootstrapper/source/faulthandler.c` (`L33-61`), `source/bootstrapper/source/kstuff_probe.c` (`L10-14`)
  - `third_party/ntfs/ntfs_write.c` (`L2262-2264, L2388, L2543-2557, L2652-2699`)
- **Primary OS / Standards Specifications:**
  - IEEE Std 1003.1 (POSIX.1-2017): `signal-safety(7)`, `sigaltstack(2)`, `sigaction(2)` (`SA_SIGINFO`, `SA_ONSTACK`), `kill(2)` (asynchronous delivery), `fsync(2)`, `rename(2)`, `sync(2)`
  - FreeBSD Kernel / Manpages: `ptrace(2)` (`PT_ATTACH`, `PT_STEP`, `PT_CONTINUE`, `PT_IO` / `proc_rwmem`), `fsync(2)` (UFS2 Soft Updates directory durability), `vm_map` / `pmap` concurrency guarantees
  - PS5 Payload SDK (`ps5-payload-dev/sdk`) & `libkernel_sys.so`: `get_page_table_stats`, `mdbg_copyin`/`mdbg_copyout`, `kernel_dynlib_*`
