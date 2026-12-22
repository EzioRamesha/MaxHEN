# Mounting, AMPR, Dumping, `app.db` & Network Filesystems (Source-Level Reference)

---

## 1. `drakmor/ampr_emu` & `quer3q/ampr-emu-ng`
- **`libkernel` Inline Detour Rules (`ampr_libkernel_hook.cpp`):**
  - Hook **both** `close` and `sceKernelClose` (`sceKernelClose` bypasses the public `close` thunk on current `libkernel`).
  - Never relocate `syscall` stubs into PRX memory (`kHookFailSyscallRelocation`); resolve leading tail jumps directly in trampoline.
  - Use a bounded `.bss` scratch lease (`64 * 16 KiB`) when rewriting `const` `sceKernelMemoryPoolBatch` entries.
- **Re-entrancy Hazard (`ampr-emu-ng`):**
  - Internal physical opens inside VFS hooks **must** call the saved raw `_open` original (`real_open`), never public `open`, or `open -> _open hook -> ampr_pack -> open` (`0xA80` B/frame) causes stack overflow within ~1s of UE5 launch.
- **Memory & FD Budgets (`ampr_emu_config.h`, `ampr-emu-ng/Makefile`):**
  - Keep all PRX pools in static **`.bss`** (`64 MiB` in `ampr_emu`, `144 MiB` in `ampr-emu-ng`) — games can have `< 42 MiB` free DMEM and `0–28 MiB` free FMEM.
  - FD cap `50`, SLRU idle cache `45` (`10 s` idle close), `EMFILE` shrinks budget by `5%` and evicts 100% idle FDs.
  - AMM-VA `EFAULT` race: retry sparse/PRT VA APR reads up to `64` times at `10 ms` intervals.
  - Bugfix: never return `mtime == 0` for an indexed `/app0` path (`ampr-emu-ng`); `dlc_emu` IPMI out-descriptor width is **24 bytes**, not 16.

---

## 2. `gasb07/ps4mount` & `gasb07/NeoEnabler`
- **`app.db` Corruption Guard (`ps4mount/src/db.c`):**
  - Open `/system_data/priv/mms/app.db` strictly read-only with `file:/system_data/priv/mms/app.db?mode=ro&nolock=1` (`SQLITE_OPEN_READONLY | SQLITE_OPEN_URI`). Even a brief shared SQLite lock can cause `SceShellCore` writes to fail and flag the DB corrupted.
- **Filesystems & Mount Drain (`ps4mount/src/main.c`):**
  - `/user` is **BFS** (no symlinks); symlink staging must live on **`/system_data`** (UFS) and be `nullfs`-mounted over `/user/app/<TID>`.
  - Detect stale/disconnected `nullfs` layers after USB unplug via `getfsstat(NULL, 0, MNT_NOWAIT)` (`statfs(path) && layers_on(path) > 0`), and wait for `/pfsmnt/<TID>-` drain after game exit.
  - Active virtual mounts during **Rest Mode** can corrupt PS5 system software — unmount/stop before standby.
- **ShellCore Userland Hooking (`NeoEnabler`):**
  - Pause `SceShellCore` with `SIGSTOP` and poll **`KERN_PROC_PROC`** (`ki_stat == 4`) — `KERN_PROC_PID` is unreliable here.
  - Allocate `text_tail` / `eh_frame` code caves from the **end** downward (`(frame_end - 512) & ~15`) so they don't collide with ShadowMount+/kstuff at the start.
  - `libSceAppInstUtil` dependency load order: `libSceIpmi → libSceSsl → libSceHttp2 → libSceSystemService → libSceNetCtl → libSceUserService → libSceAppInstUtil`.
  - Model check: `sysctlbyname("machdep.icc.hw_model", ...)` (`strstr("CFI-7")` = PS5 Pro).

---

## 3. `EchoStretch/dump_runner`, `ps5-app-dumper`, `ps5-self-pager` & `seregonwar/sprxdump`
- **`/system_ex` & `nullfs` (`dump_runner.cpp`):**
  - `nmount(MNT_UPDATE)`: `from="/dev/ssd0.system_ex"`, `fspath="/system_ex"`, `fstype="exfatfs"`, `large="yes"`, `timezone="static"`, `async`, `ignoreacl`.
  - `nullfs`: `nmount(0)` with `fstype="nullfs"`, `from=src`, `fspath=/system_ex/app/<TID>`.
- **Sideloaded Title Launch (`ps5-app-dumper/source/app_launch.c`):**
  - Claim `SHELLCORE_AUTHID = 0x4801000000000013ULL` and call **`sceLncUtilLaunchApp`** (`sceSystemServiceLaunchApp` returns `0x80940005` for sideloaded titles).
  - Pad `KERN_PROC_PROC` buffer size by `+ size / 8` between sizing and fetch `sysctl` calls.
- **Live Memory & SELF Mapping (`ps5-self-pager`, `sprxdump`, `drakmor/ftpsrv`):**
  - `sprxdump`: PS5 `.text` is mapped **`PROT_EXEC` (`0x4`) without `PROT_READ`**, and module image segments have `KVME_TYPE_PS5_MODULE = 9`. Always filter `KVME_PROT_READ | KVME_PROT_EXEC`, and use `kernel_dynlib_*` + `mdbg_copyout` (`32 KiB` chunks).
  - `ps5-self-pager` / `drakmor/ftpsrv`: global `pagertab[2]` swap (`vnodepagerops` ↔ `selfpagerops`) has a 20–60 µs global race window. On FW >= `9.00`, `mmap` offset requires `(ind << 32) | (aligned_vaddr & (0x200000 - 1))` (`SUPERPAGE_SIZE = 0x200000`). Skip `-app0-patch0-union` dirs when scanning `/mnt/sandbox/pfsmnt`.

---

## 4. `drakmor/ftpsrv`, `Marice/ps5-smbd` & `abcde6543/PS5-NTFS-BROWSER`
- **`drakmor/ftpsrv`:** Virtual `/proc` (`RETR /proc/_all_`, `DELE /proc/<pid>_...` -> `SIGKILL`), `MTRW` remounts `/preinst`/`/system`/`/system_ex` RW, `AUTHID <hex>` sets `ucred` authid.
- **`Marice/ps5-smbd`:** SMB `3.0–3.1.1` (`libsmb2`, `AES-CMAC` signing for Win11) on `:445`, exposes each `/mnt/ext*` and `/mnt/usb*` (`st_dev != parent.st_dev`) as its own share so Windows sees real per-drive free space; discovery on UDP `137` (NetBIOS), `5353` (mDNS), `5355` (LLMNR), `3702`/TCP `5357` (WS-Discovery).
- **`PS5-NTFS-BROWSER`:** Userspace NTFS over raw block device (`DIOCGMEDIASIZE`/`DIOCGSECTORSIZE`), 8 MiB LRU cache (`128 * 64 KiB`), GPT -> MBR -> superfloppy scan, USA multi-sector fixups (`USN` torn-write check), `LZNT1` decompression, read-only guard on dirty Windows unmounts.
