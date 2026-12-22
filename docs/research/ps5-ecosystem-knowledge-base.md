# PS5 & PS4 Homebrew Ecosystem Knowledge Base (Full 456-Repo + Codebase Audit)

> **Coverage:**
> - **Catalog & README/Metadata Audit:** **456 / 456** repositories in [`nexgen999/PS5-Repository-List`](https://nexgen999.github.io/PS5-Repository-List/) (`json/repos-database.json`, 28 categories) across 7 parallel thematic batches (`44 + 62 + 50 + 91 + 70 + 65 + 74 = 456`).
> - **Direct Source Codebase Audit:** **57** core PS5 engineering repositories shallow-cloned; **31** highest-signal C/C++/Rust codebases inspected at the source-file level (syscalls, ioctls, structs, race guards, and bugfixes).

---

## 1. Critical Kernel, Memory & Patching Invariants (Source-Verified)

These are real, production-discovered kernel/runtime traps verified directly in C/C++/Rust source code:

1. **FW 8.40+ Physical-Mapping Hook Eviction (`sunnyqeen/autokstuff` — `smp/sm_kstuff.c`)**
   - Hook writes on FW 8.40+ via physical mapping do **not** dirty the executable's file-backed VM page; pageout can silently reload the original signed instructions over the hook.
   - **Fix:** Call `KEKCALL_REMOTE_SYSCALL` with `SYS_mlock` (`0x4000`-aligned, overflow-checked) on target text pages **before** writing hooks.
2. **`addr & 0xFF == 0xFF` Write Bug (`Pharaoh2k/ps5debug-NG` — `write_policy.h`, `sys_proc_rw.c`, `kern_rw_fast.c`)**
   - Both `mdbg` (`syscall 573`, cmd `{1, 0x12|0x13}`, `kCoredumpAuth = 0x4800000000000006ULL`) and pipe/`IPV6_2292PKTOPTIONS` (`syscall 0x69`) kernel R/W fail or corrupt when `(addr & 0xFF) == 0xFF`.
   - **Fix:** Shift back 1 byte (`addr - 1`, `len + 1`), read/preserve the leading byte, write `prefixed`, and read back to verify (under mutex). Tag hot kernel R/W helpers `__attribute__((target("no-avx")))`.
3. **`rootvnode` Double-Release Kernel Panic on Exit (`Blaze414/ps5-theme` — `src/platform_ps5.c`, `drakmor/ps5-hwinfo`)**
   - SDK `kernel_set_proc_rootdir` / `jaildir` setters do **not** take vnode references. Leaving a process's `rootdir`/`jaildir` pointing at `rootvnode` on exit double-releases it (causing a kernel panic by the ~4th exit).
   - **Fix:** Save `start_rootdir` / `start_jaildir` at init and **restore them before `_exit()`**.
4. **16 KiB (`0x4000`) Kernel Page Granules & `exit(0)` `SIGSYS` (Batch 6 emulators — `Vita3K-PS5`, `Yahballon/*`)**
   - PS5 protects memory in **16 KiB** pages (`0x4000`) even though `sysconf` reports `4096`.
   - Standard libc `exit(0)` inside a native title triggers **`SIGSYS` (signal 12)**; titles must exit via `sceSystemServiceLoadExec("exit", nullptr)`.
5. **PS5 Execute-Only `.text` & Module Clusters (`seregonwar/sprxdump` — `src/sprxdump.c`)**
   - Code segments in PS5 processes are mapped `PROT_EXEC` (`0x4`) **without `PROT_READ`**, and module clusters use `KVME_TYPE_PS5_MODULE = 9`. Filtering `KERN_PROC_VMMAP` for `KVME_PROT_READ` silently drops `.text`. Always check `KVME_PROT_READ | KVME_PROT_EXEC` and prefer `kernel_dynlib_*` + `mdbg_copyout` (`32 KiB` chunks).
6. **`kstuff-lite` Hot-Path & Safety Patterns (`EchoStretch/kstuff-lite`, `drakmor/kstuff-lite`)**
   - Extract `getppid` kekcall args directly from `td_frame` rather than brittle stack-stash offsets (`EchoStretch/kstuff-lite`).
   - Cache stable per-CPU `virt2phys` mappings (up to 2 physical segments for page-crossing structs) with `__ATOMIC_RELEASE`/`__ATOMIC_ACQUIRE`, keep direct-map PTEs **non-global** to prevent stale TLB translations, and return `EFAULT` on partial trap-frame reads.
   - Never partially emulate chained SBL crypto requests (`emulated < total` → fail cleanly), and enter/exit FPU lazily only when a fake-key HMAC/XTS message matches (`drakmor/kstuff-lite`).
   - Toggle `kstuff` cleanly via `sysentvec + 14` (`0xdeb7` ↔ `0xffff`, offsets up to FW `14.23` in `autokstuff`) only after verifying the current value is one of those two sentinels.
7. **`elfldr` FW `14.00+` & `SIGSTOP` Polling (`ps5-payload-dev/elfldr`, `gasb07/NeoEnabler`)**
   - `elfldr_spawn` `main_offset` changed from `58` (`fw < 0x14000000`) to `63` (`fw >= 0x14000000`).
   - When pausing `SceShellCore` with `SIGSTOP` for userland patching, poll **`KERN_PROC_PROC`** (`ki_stat == 4`), not `KERN_PROC_PID` (`NeoEnabler`), pad the `sysctl` buffer by `+ size / 8` (`ps5-app-dumper`), and allocate ShellCore code caves from the **end** of the tail/`eh_frame` to avoid colliding with ShadowMount+/kstuff.
8. **SDK Bugs to Audit Against (`ps5-payload-dev/sdk`, `Pharaoh2k/ps5debug-NG`, `Soonniicc/kstuff-a53`)**
   - `ps5-payload-dev/sdk`: `kernel_proc_copyin`/`copyout` buffer overflows and `crt` dangling list entries on library close.
   - `ps5debug-NG`: HW breakpoints/watchpoints require full `0xB8`-byte `struct dbreg`.
   - `kstuff-a53`: Reading sandbox `d_name` after `closedir()` corrupted first-launch BackPork mount paths; also defer `kqueue` rearming across rest/resume until active sandbox mounts drain.

---

## 2. Filesystem, Database, Mounting & Rest-Mode Invariants

1. **Mount Path Length & Filesystem Types (`Blaze414/ps5-theme`, `gasb07/ps4mount`, `drakmor/ftpsrv`)**
   - `MNAMELEN == 88` (`plat_mount_path_max() == 87` chars) on PS5's FreeBSD 11-derived kernel.
   - `/user` is **BFS** (no symlinks); symlink staging must live on **`/system_data`** (UFS) and be `nullfs`-mounted over `/user/app/<TID>` (`ps4mount`).
   - `/system_ex` remount: `nmount(MNT_UPDATE)` with `fstype="exfatfs"`, `from="/dev/ssd0.system_ex"`, `fspath="/system_ex"`, `large="yes"`, `timezone="static"`, `async`, `ignoreacl` (`dump_runner`, `ftpsrv`).
2. **Never Lock or Blindly Write `app.db` (`gasb07/ps4mount`, `xvvulcanvx/PS5-TabShifter`, `Forte500/ps5-youtube-update-blocker`)**
   - Reading `app.db` with normal SQLite locking can block `SceShellCore` and trigger a **"Database corrupted"** flag; always open read-only with `file:/system_data/priv/mms/app.db?mode=ro&nolock=1` (`ps4mount`).
   - **Dual-schema reality (`PS5-TabShifter`):** FW `5.00–10.xx` uses `field_list` arrays while FW `11.00–13.60` uses flat JSON across both `appinfo.db` and `app.db` (concept bitmasks: `1162` Games, `2236` Media).
   - **In-place zero-SQLite patching (`ps5-youtube-update-blocker`):** Refuse if `-journal` or `-wal` exists, atomic-backup first, walk only **live** B-tree cells (refusing overflowed rows), overwrite equal-length strings (`99.999.999` / `http://localhost   `), and SHA-256 readback-verify.
3. **Overlay Unmounting & Rest-Mode Hazards (`Blaze414/ps5-theme`, `gasb07/ps4mount`, `gcoding97/PS5-Game-Compressor`)**
   - **Never force-unmount** stacked `nullfs` system views (`MNT_FORCE` breaks stacked views until reboot); retry `unmount(on, 0)` on `EBUSY` (`ps5-theme`).
   - On rest/reboot/shutdown, **`take_out_early()`** must unmount ShellUI `/user` overlays seconds before ShellUI exits, or the OS may delete empty real `/user` directories (e.g. `/user/bgft`) (`ps5-theme`).
   - Active virtual mounts (`ps4mount`) during Rest Mode can corrupt PS5 system software; long background jobs should renew the auto-rest timer during destructive phases and persist state rather than blindly auto-retrying (`gcoding97/PS5-Game-Compressor`).
   - Detect stale/disconnected `nullfs` layers via `getfsstat(MNT_NOWAIT)` (`layers_on(path)`), not `statfs` alone, and wait for `/pfsmnt/<TID>-` drain before teardown (`ps4mount`).
4. **AMPR / VFS Hook & Title Launch Rules (`drakmor/ampr_emu`, `quer3q/ampr-emu-ng`, `EchoStretch/ps5-app-dumper`)**
   - Hook **both** `close` and `sceKernelClose` (`sceKernelClose` bypasses `close`); never relocate `syscall` stubs into PRX memory; keep PRX memory pools in static **`.bss`** (games can have <42 MiB free DMEM and 0–28 MiB FMEM).
   - Inside VFS hooks, internal physical opens must call the saved raw `_open` original to avoid recursive stack overflow (`ampr-emu-ng`).
   - Use `SHELLCORE_AUTHID = 0x4801000000000013ULL` + **`sceLncUtilLaunchApp`** for sideloaded titles (`sceSystemServiceLaunchApp` returns `0x80940005`), and load `libSceAppInstUtil` dependencies in exact order (`Ipmi → Ssl → Http2 → SystemService → NetCtl → UserService → AppInstUtil`, `NeoEnabler`).
   - Note `dlc_emu` fix: IPMI out-descriptor width is **24 bytes**, not 16. Note `ampr-emu-ng` fix: never return `mtime == 0` for an indexed `/app0` path.

---

## 3. Hardware, Thermal, Audio, Telemetry & Overlay APIs

1. **Fan & Thermal Control (`/dev/icc_fan` — `drakmor/fan_target`, `drakmor/ps5-hwinfo`, `MiladRTX/Breeze`)**
   - Ioctls: `0xC01C8F08` (GET 28 B), `0xC01C8F07` (SET 28 B — **do not probe as getter**), `0xC0148F09` (EXT 20 B: `duty_q10` @ `+12`, `temp_c256` @ `+16`), `0x80018F0A` (SET_MODE 1 B).
   - **Critical encoding (`Breeze`):** Target is **8.8 fixed-point (`1/256 °C`)** at `le32(buf + 4)`, not just whole-degree byte 5, and `b[0] || b[1]` reports ICC errors even when `ioctl()` returns `0`.
   - **Gold-standard fail-safes (`Breeze`):** Out-of-process `breeze-guard.elf` blocking on `flock(LOCK_EX)` (restores stock instantly if main ELF is `SIGKILL`ed), 64 KiB `sigaltstack` async-signal-safe crash handler, hard **>88 °C** full-cooling ceiling, and `sysctl(KERN_PROC_PID)` process-name check before takeover.
2. **Hardware Telemetry (`drakmor/ps5-hwinfo`, `porhe911/Common-FPS-for-PS5`, `smoxa/ps5-new-overlay`)**
   - `/dev/dce`: ioctl `0x80308217UL` (with `0xffffffff80308217ULL` sign-extended fallback), `0x60`-byte output, adaptive 12-qword monotonic counter scan. Also checks `/system_tmp/fps_sample` (`'OFPS'` magic).
   - Power/clocks/RAM: `sceKernelGetSocPowerConsumption` (`0x70` B: 8 rails × `{mW, mV, mA}`), `sceKernelGetSocClock(u32[26])`, `sceKernelGetCpuCoreClock(int[8])`, `sceKernelGetSocSensorTemperature(2, &ssd_temp)`, `get_page_table_stats(1, 1|2)` (RAM/VRAM proxy), syscall `733` (`RESIDENT_FMEM_COUNT_SYSCALL`).
   - True foreground game state (`ps-game-state-lib`): parse `kern.msgbuf` for `VideoOut: shared` + `SetControllerFocus` rather than trusting loaded PIDs.
3. **System Audio Capture & HDMI Passthrough (`hebiii994/ps5-solobridge`, `sainsaji/PS5-Audio-Passthrough-Research`)**
   - **Capture (`libSceAvcap2.sprx`):** **Must load `libSceIpmi.sprx` before `libSceAvcap2.sprx`** or the first IPC call kills the process with no signal. `open_param` (`0x38` B) with `source = 2` captures full Remote Play mix (game + system, 48 kHz float32 stereo); `0x81950008u` signals session closed on game exit.
   - **Passthrough (`libSceAudioOut`):** Works inside **ordinary sandboxed homebrew** (must link directly; `sceKernelDlsym` is blocked in sandbox). Call `sceAudioOutExOpen(0xFF, mode)` **before** `sceAudioOutExConfigureOutput(..., target=1)` and restore `0xFF` on exit.
4. **ShellUI Overlays (`stupiditytries/kabuki-ps5`, `smoxa/ps5-new-overlay`)**
   - Runtime `mono_class_get_parent()` inheritance walk avoids hardcoded FW allowlists (`kabuki-ps5`).
   - `/system_tmp` is only **`~256 KB`** — rotate overlay logs aggressively (`48 KB` in `kabuki-ps5`).
   - Preserve stopped ShellUI thread's `RSP`/`RBP` during remote `pthread_create` stager calls (`remote_call.cpp`), and use an x86-64 prologue decoder (`14..16` B, rejecting `0x67`, relative branches, and RIP-relative ModRM) for safe inline hooks.

---

## 4. Category-Wide Ecosystem Landscape (All 456 Repos)

| Category Group | Count | Key Verified Projects | Dominant Stack / Key Ecosystem Lesson |
|---|---|---|---|
| **HEN, Kstuff, Debug, WebKit, Cheats, Overlays** | 44 | `kstuff-lite` (`EchoStretch`/`drakmor`), `autokstuff`, `kstuff-a53`, `etaHEN`, `onionHEN` (closed), `HYPERHEN`, `ps5debug-NG`, `elfldr`, `klogsrv`, `MemDBG`, `PSXTERM`, `ps5-hwinfo`, `ps5-self-pager`, `sprxdump`, `ps5-webkit-autoloader`, `CheatRunner`, `Common-FPS-for-PS5`, `ps5-new-overlay` | `td_frame` kekcalls, `mlock` before 8.40+ hooks, `0xFF` R/W prefix fix, `ps5-unified-autoloader` `SceNKWebProcess` URI exit (`pshomeui:navigateToHome`) instead of `SIGKILL`. |
| **Dump, PKG, Saves, Explorer, Stores/PatchDL** | 62 | `ShadowMountPlus`, `ampr-emu-ng`, `BackPork`, `NeoEnabler`, `ps4mount`, `ps5-app-dumper`, `dlc_emu`, `pgo_stub`, `ps5-dump-forge`, `ps5-pkg-manager`, `PS5-Game-Compressor`, `garlic-savemgr`, `MacheteSVG`, `ps5-web-file-manager`, `BFpilot`, `DriveHop`, `ps5-patchdl` | Zero-temp-copy streaming, atomic `.tmp` staging, ~9 MB idle RAM (`BFpilot`), Sony `ver.xml` HMAC-SHA256 (`ps5-patchdl`), `SAVEDATA_BLOCKS` preservation (`garlic-savemgr`). |
| **Server, Remote, DNS, Fan, Themes, Cloud** | 50 | `ftpsrv` (`ps5-payload-dev`/`drakmor`), `zftpd`, `websrv`, `ps5-smbd`, `PS5-NTFS-BROWSER`, `PS5-Network-Mounting`, `ps5upload`, `nanoDNS`, `chukei-dns`, `ps5-youtube-update-blocker`, `Breeze`, `ps5-theme`, `LiveShell`, `kabuki-ps5`, `ProsperoLight`, `ProsperoSunshine` | `zftpd` `sendfile` + staged-PKG reclaim; `ps5-smbd` per-drive shares + WSD/mDNS/LLMNR/NetBIOS; `PS5-NTFS-BROWSER` USA fixups + LZNT1; `PS5-Network-Mounting` `--wrap` is process-local only (no `/dev/fuse`). |
| **Utilities, Pad Bridges, AI, PC Dev** | 91 | `PoorDS4`, `OmniPad-PS5`, `TacHen`, `PS5_DevTools`, `ps5-exporter`, `PS5-TabShifter`, `hush`, `ps5-60FPS`, `ps5-web-browser-fullscreen`, `unrar-ps5`, `trophy`, `PS5LM`/`Plus`, `ProsperoAI`, `PS5Debug-studio` | `PS5_DevTools` auto crash capture + hash-matched ELF symbolication; `OmniPad` FW 13.60 `0x803B0006` profile error; native titles get ~11.4–12 GiB + RADV GPU vs ~6 GiB CPU-only payloads. |
| **Audio, Video Players & PS5 Linux** | 70 | `HearBridge-PS5`, `BlueV`, `ps5-solobridge`, `PS5-Audio-Passthrough-Research`, `EVO-PLAYER-PS5`, `VLC`, `BFplayer`, `ps5-linux-loader` (+ Pro/MultiBoot), `ps5-linux-patches`, `ps5-rocm`, `ps5-linux-dma-bounce-fix` | `libSceAvcap2` Remote Play mix; `ps5-linux-loader` Pro HV @ `0x8E0000000` + 8 `viola_*.bin` + Pro DDR5 (17.44 GiB); xHCI USB freeze = AMD Data Fabric MCE Bank 45 (`swiotlb` fix). |
| **Emulators & Compatibility Layers** | 65 | `PS5SX2`, `Crux2`, `SwanStationPS5`, `Porpoise`, `ProsperoEden`, `EglantinePS5`, `XPSemu`, `PS5X360`, `PS5_RetroArch`, `PlayShell`, `prospero-win`, `PC5`, `playden-ps5`, `KB-RPCS3` (source-only) | Sandbox blocks `/mnt/usb*`/`/mnt/ext*` `readdir` without HEN/helper unlock; **RPCS3 GPL-2.0-only + GPL-3.0 SDK conflict** forbids binary redistribution; Title ID collisions are common. |
| **Static Recompilations & Ports** | 74 | `mp3-ps5`, `mgr-ps5`, `LostOdysseyRecompPS5`, `SavageWindRecomp`, `PS5_Burnout3`, `PS5_SwitchWaker`, `PS5_Ghostship`, `Hydroid`, `PS5_vkQuake`, `ProsperoCraft`, `GWEN-RePLAY-PS5` | **`kstuff` causes >2× FPS drop** (`PS5_vkQuake`: 119.88 FPS paused vs 52–55 FPS active); `statfs` not exported to titles; Wine pagefile + VRAM cap for 12 GiB shared RAM. |

---

## 5. High-Impact Actionable Improvements for MaxHEN

1. **Harden Kernel / Memory / Hook Primitives:**
   - Ensure any physical-mapping hook writes on FW 8.40+ `mlock` (`0x4000`-aligned) the target text pages first (`autokstuff`).
   - Add the `addr & 0xFF == 0xFF` 1-byte prefix + readback guard to all `mdbg`/kernel R/W paths (`ps5debug-NG`).
   - Audit `rootdir`/`jaildir` save/restore on process exit (`ps5-theme`) and `main_offset` 58 vs 63 for FW 14.00+ (`elfldr`).
2. **Harden `app.db` & Mount Lifecycle:**
   - Ensure any `app.db` inspection uses `mode=ro&nolock=1` (`ps4mount`) and any DB edits handle both `field_list` (≤10.xx) and flat JSON (≥11.00) schemas (`PS5-TabShifter`).
   - Add `take_out_early()`-style pre-shutdown/rest unmount hooks and `getfsstat` stale-layer checks; avoid `MNT_FORCE` on stacked system `nullfs` mounts.
3. **Thermal & Crash Diagnostics:**
   - Upgrade fan control to **8.8 fixed-point `1/256 °C`** (`Breeze`), check `b[0] || b[1]` ICC status, enforce a hard `>88 °C` safety ceiling, and consider an `flock`-guarded watchdog/signal handler to restore stock fan on crash/`SIGKILL`.
   - Adopt `PS5_DevTools`-style crash ring-buffer + ELF hash symbolication and `/system_tmp` log rotation (`48 KB` cap).
4. **Next Ecosystem Features:**
   - **PS5 `PPSA*` official patch resolution** (`prosperopatches.com` `data-key` + `/api/internal`) to match our new `CUSA*` Sony `ver.xml` flow.
   - **Automatic `kstuff` pause/resume on game launch** (addressing the >2× FPS penalty measured in `PS5_vkQuake`).
   - **Unified sandbox directory-listing / `sceLncUtilLaunchApp` IPC** + optional `libSceAvcap2` local browser audio streaming (`HearBridge-Browser` pattern).
