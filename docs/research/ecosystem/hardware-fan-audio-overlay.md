# Hardware, Thermal/Fan, Audio, Overlays & DB Patching (Source-Level Reference)

---

## 1. Thermal, Fan & Hardware Telemetry (`/dev/icc_fan`, `/dev/dce`, `ps5-hwinfo`)
- **`/dev/icc_fan` (`fan_target`, `ps5-hwinfo`, `Breeze`):**
  - `ICC_FAN_SET = 0xC01C8F07UL` (28 B — **do not probe as getter**), `ICC_FAN_GET = 0xC01C8F08UL` (28 B), `ICC_FAN_EXT = 0xC0148F09UL` (20 B: `duty_q10` @ `+12`, `temp_c256` @ `+16`), `ICC_FAN_SET_MODE = 0x80018F0AUL` (1 B).
  - **8.8 fixed-point encoding (`Breeze`):** Target temperature is `1/256 °C` at `le32(buf + 4)`. Check `buf[0] != 0 || buf[1] != 0` after `ioctl()` even when `ioctl()` returns `0`.
  - **Fail-safes (`Breeze`):** Out-of-process `breeze-guard.elf` blocking on `flock(LOCK_EX)` restores stock target on `SIGKILL`/crash; 64 KiB `sigaltstack` async-signal-safe crash handler; hard **`> 88 °C`** full-cooling ceiling; `sysctl(KERN_PROC_PID)` `ki_comm` check before takeover.
- **Hardware Telemetry (`drakmor/ps5-hwinfo`):**
  - `AUTHID = 0x4800000000000010ULL`. Registry fan policy key `0x78408C00u` (`sceRegMgrGetInt`).
  - Syscall `733` (`RESIDENT_FMEM_COUNT_SYSCALL`): `(pid, type /*0=vm0, 10=vm10*/, &size_pages, &avail_pages)` (`16 KiB` pages).
  - `sceKernelGetSocPowerConsumption(raw[0x70])`: 8 rails × 3 `u32` `{power_mw, voltage_mv, current_ma}` (`0`=GPU Core, `1`=GPU IO, `2`=CPU+SoC, `3`=CPU IO, `4–7`=GDDR6).
  - `sceKernelGetSocClock(u32[26])` (`20`=GFXCLK, `23`=UCLK, `24`=FCLK, `25`=GPU Boost Limit); `get_page_table_stats(1, 1|2)` (RAM/VRAM proxy).
- **`/dev/dce` FPS Sampling (`Common-FPS-for-PS5`, `ps5-new-overlay`):**
  - Ioctl `0x80308217UL` + sign-extended fallback `0xFFFFFFFF80308217ULL`, `0x60`-byte output (12 × `uint64_t`), adaptive 12-qword monotonic counter scan. Also `/system_tmp/fps_sample` (`'OFPS'` `0x4F465053u` magic). Note FreeBSD `CLOCK_MONOTONIC = 4`.

---

## 2. System Audio Capture & HDMI Passthrough
- **System Audio Capture (`hebiii994/ps5-solobridge`):**
  - **Mandatory load order:** Load `/system/common/lib/libSceIpmi.sprx` **before** `/system/common/lib/libSceAvcap2.sprx` (otherwise first IPC call kills process with no signal).
  - NIDs: `sceAvcap2Initialize` (`svzPXluOz8U`), `sceAvcap2Terminate` (`gojqghDU+1Y`), `sceAvcap2OpenAudio` (`3nHpE7Dp5SE`), `sceAvcap2Close` (`tR7gPe1i8hw`), `sceAvcap2Start` (`8CGNCwBsItI`), `sceAvcap2Stop` (`Z5dKK0xnQ8g`), `sceAvcap2ReadAudio` (`WhsHggqdwcg`).
  - `open_param` (`0x38` B): `source = 2` (Remote Play mix: game + system; `0` = game only), `mode = 0` (48 kHz float32 stereo). `0x81950002u` = empty, `0x81950004u` = overrun, `0x81950008u` = session closed (game exit -> restart).
  - UAC2 USB DACs work at `uid=1` via `/dev/ugen%d.%d` (`USB_GET_DEVICE_DESC`, `USB_GET_FULL_DESC`, `USB_SET_ALTINTERFACE`, `USB_DO_REQUEST`) + `/dev/usb/%d.%d.%d` (`1` packet per `125 µs` microframe).
- **Sandbox-Safe HDMI Bitstream Passthrough (`sainsaji/PS5-Audio-Passthrough-Research`):**
  - Works inside ordinary sandboxed homebrew (must link `libSceAudioOut` directly; `sceKernelDlsym` is blocked in sandbox).
  - **Mandatory order:** `sceAudioOutExOpen(0xFF, mode)` **first** -> `sceAudioOutExConfigureOutput(0, 0, mode, 1 /*HDMI*/, 0)` -> IEC 61937 bursts (`Pa=0xF872`, `Pb=0x4E1F`) -> drain `sceAudioOutOutput(h, NULL)` -> close -> restore `0xFF`.
  - Modes: `0`=AC-3, `1`=AAC/ADTS, `2`=DTS, `3`=E-AC-3, `4`=DTS-HD Type IV, `5`=LPCM 2ch / Sys `5`=TrueHD MAT (`768 kHz` 8ch), `6`=LPCM 5.1, `10`=DD+/JOC Atmos, `0xFF`=reset.

---

## 3. ShellUI Overlays, Themes, SQLite & DNS
- **`stupiditytries/kabuki-ps5`:**
  - Runtime `mono_class_get_parent()` inheritance walk avoids brittle FW allowlists; passive overlay scene (`Focusable=0`, `ScreenFixedTransform=1`, `ScreenRenderOverlay=1`).
  - `/system_tmp` is only **`~256 KB`** — rotate overlay logs at `48 KB`.
  - `call_until_breakpoint_on_target_stack`: preserves ShellUI's `RSP`/`RBP`, only swaps `RIP` + `RDI..R9`, `int3` breakpoint.
  - x86-64 prologue decoder (`14..16` B) rejects `0x67`, relative branches (`e8/e9/eb/70-7f/e0-e3/0f 80-8f`), and RIP-relative ModRM (`mod=0, rm=5`).
- **`Blaze414/ps5-theme`:**
  - **`rootvnode` panic fix:** Save `start_rootdir` / `start_jaildir` in `plat_init()` and restore in `plat_leave()` before `_exit()` (SDK setters don't take vnode refs).
  - `MNAMELEN == 88` (`plat_mount_path_max() == 87`). **Never** `MNT_FORCE`-unmount stacked `nullfs` views; retry `unmount(on, 0)` on `EBUSY`.
  - `take_out_early()` unmounts ShellUI `/user` overlays seconds before rest/shutdown so OS doesn't delete empty `/user` dirs (`/user/bgft`).
- **`Forte500/ps5-youtube-update-blocker`:**
  - Zero-SQLite B-tree patcher on `/system_data/priv/mms/appinfo.db`: refuses `-journal`/`-wal` sidecars, atomic backup, walks **live** cells only (refuses overflowed rows), equal-length overwrite (`99.999.999` / `http://localhost   `), SHA-256 readback verification.
- **`drakmor/nanoDNS`:**
  - Port `53` (`127.0.0.1` / `::1`), `timeout_ms=1500` budget, wildcard `[overrides]` + `[exceptions]` allowlist (`feature.api.playstation.com`, `*.stun.playstation.net`, `ena/post.net.playstation.net`, `gst.prod.dl.playstation.net`).
