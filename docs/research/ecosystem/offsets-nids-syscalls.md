# Consolidated Firmware Offsets, Syscalls, Ioctls, Structs & NIDs

> Single-lookup engineering table verified from `kstuff-lite`, `autokstuff`, `ps5debug-NG`, `elfldr`, `ps5-hwinfo`, `Breeze`, `Common-FPS-for-PS5`, `ps5-solobridge`, `PS5-Audio-Passthrough-Research`, `NeoEnabler`, `ps5-self-pager`, and `ps5-patchdl`.

---

## 1. Key Syscalls & Kekcalls

| Number / ID | Name / Purpose | Arguments / Notes | Source Repo |
|---|---|---|---|
| `573` (`0x23d`) | `mdbg_call` | `cmd={1, 0x12=read\|0x13=write}`, `args={pid, src, dst, len}`, requires `authid=0x4800000000000006ULL` (`kCoredumpAuth`); **guard `(addr & 0xFF) == 0xFF`** | `ps5debug-NG`, `Common-FPS` |
| `733` | `RESIDENT_FMEM_COUNT_SYSCALL` | `(pid, type /*0=vm0, 10=vm10*/, &size_pages, &avail_pages)` (`16 KiB` pages) | `ps5-hwinfo` |
| `0x25b` (`603`) | `rdup` | `(other_pid, fd)` remote FD duplication | `elfldr` |
| `0x23b` (`571`) | `sys_budget_set` | `(0)` reset process memory budget | `elfldr` |
| `0x217` / `0x2cd` | `SYS_dl_get_list` / `SYS_dl_get_info_2` | Dynamic library handle & section lookup | `ps5-new-overlay` |
| `0x000000027` | `KEKCALL_GETPPID` | `0x1..=READ_DR`, `0x2..=WRITE_DR`, `0x3..=RDMSR`, `0x5..=REMOTE_SYSCALL`, `0xffffffff..=CHECK` | `kstuff-lite` |

---

## 2. Device Ioctls

| Device | Ioctl | Size | Notes | Source Repo |
|---|---|---|---|---|
| `/dev/icc_fan` | `0xC01C8F08UL` | `28 B` | GET autoservo; target is **8.8 fixed-point `1/256 °C`** at `le32(buf+4)`; check `b[0]\|\|b[1]` | `Breeze`, `fan_target` |
| `/dev/icc_fan` | `0xC01C8F07UL` | `28 B` | SET autoservo (**never probe as getter**); check `b[0]\|\|b[1]` | `Breeze`, `ps5-hwinfo` |
| `/dev/icc_fan` | `0xC0148F09UL` | `20 B` | EXT channel state: `duty_q10` @ `+12`, `temp_c256` @ `+16` | `Breeze` |
| `/dev/icc_fan` | `0x80018F0AUL` | `1 B` | SET_MODE (`0..3`) | `ps5-hwinfo` |
| `/dev/dce` | `0x80308217UL` (`0xFFFFFFFF80308217ULL`) | `0x60 B` | Flip counter; arg `{0x10000000A, 0x8000000000, ...}`; scan 12 qwords if slot 1 is 0 | `Common-FPS-for-PS5` |
| `/dev/nsfsctl` | `0xC0406E00UL` / `0xC0406E01UL` | `0x40 B` | `CREATE_REDIRECT` / `DELETE_REDIRECT` (`OVERLAY=1`, `PLAIN=2`) | `autokstuff` |
| `/dev/gbase` | `0x4004B200u` / `0x4004B202u` | `4 B` | GPU pipe0 PCIe gen / UB flag | `ps5-hwinfo` |

---

## 3. AuthIDs & Kernel Struct Offsets

- **AuthIDs:**
  - `kPtraceAuthId`: `0x4800000000010003ULL`
  - `kShellCoreAuthId`: `0x4801000000000013ULL`
  - `kCoredumpAuth`: `0x4800000000000006ULL`
  - `kHwinfoAuth`: `0x4800000000000010ULL`
- **Kernel `proc` / `ucred` / `kthread`:**
  - `kinfo_proc`: `ki_structsize` @ `+0`, `ki_pid` @ `+72`, `ki_stat` @ `+76` (`SSTOP=4`), `ki_tdname` @ `+447`.
  - `proc`: `p_ucred` @ `+0x40`, `p_pid` @ `+0xbc`, `vmspace` @ `+0x200`, `dynlib` list @ `+0x3e8`.
  - `ucred`: `authid` @ `+0x58`, `caps[0..1]` @ `+0x60/+0x68`, `sceAttr[0]` @ `+0x83` (`0x80` = unsandboxed).
  - `kthread`: `lwpid` @ `+0x9c`, `td_pcb` @ `+0x3f8` (`DR0..7` @ `pcb+0x78..0xa0`, `kfpu` @ `pcb+0x148` `0x340`B), `td_frame` @ `+0x460` (`0x110`B).
  - `elfldr_spawn`: `main_offset = (fw < 0x14000000) ? 58 : 63`.
  - `app_info` `ATTRIBUTE` offset: `0x26c` (`1.00–10.60`), `0x1f4` (`11.00–13.00`), `0x214` (otherwise).

---

## 4. Key Sony NIDs & Crypto Keys

- **`libkernel`:** `getpid` = `HoLVWNanBBc` (`+0xa` = raw `syscall` gadget).
- **`libSceAvcap2` (must load `libSceIpmi.sprx` first!):**
  - `sceAvcap2Initialize`: `svzPXluOz8U`, `Terminate`: `gojqghDU+1Y`
  - `OpenAudio`: `3nHpE7Dp5SE`, `Close`: `tR7gPe1i8hw`, `Start`: `8CGNCwBsItI`, `Stop`: `Z5dKK0xnQ8g`, `ReadAudio`: `WhsHggqdwcg`
- **`libSceAudioOut` (sandbox-safe direct link):**
  - `sceAudioOutExOpen`: `6X6dp+07h4U`, `ExClose`: `0TfjSulCV2A`, `ExConfigureOutput`: `VcE+gXSwFXI`
  - `SysOpen`: `MGkAS4ncQ90`, `SysClose`: `pKY2S4K-6Mg`, `SysConfigureOutput`: `ktdp5iauPQc`
  - `Output`: `QOQtbeDqsT4`, `SysGetHdmiMonitorInfo`: `Tf9-yOJwF-A`
- **PS4 Official Update `ver.xml` HMAC-SHA256 Key (`ps5-patchdl`):**
  - `HMAC-SHA256(key, "np_" + TID)` -> `https://gs-sec.ww.np.dl.playstation.net/plo/np/<TID>/<hex>/<TID>-ver.xml`
  - `PS4_UPDATE_KEY[32]`: `AD 62 E3 7F 90 5E 06 BC 19 59 31 42 28 1C 11 2C EC 0E 7E C3 E9 7E FD CA EF CD BA AF A6 37 8D 84`
