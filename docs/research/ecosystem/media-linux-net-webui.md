# Media, PS5 Linux, Saves, Stores & Crash Diagnostics Reference

---

## 1. PS5 Linux (`ps5-linux-loader`, `ps5-linux-patches`, `ps5-rocm`)
- **Hardware & HV Differences:**
  - **PS5 Pro:** HV sits at `0x8E0000000`, requires dumping **8 `viola_*.bin` GPU firmware files** (`12.xx-linux-loader-pro-beta`), and exposes **Pro DDR5** (`17.44 GiB` total RAM vs `15.47 GiB` GDDR6-only in `soniciso1/ps5-linux-loader`).
  - **Pro BT (`0e8d:3605`):** Bind IF3 only, WMT routing to `wIndex 3`, bulk OUT `0x0d` (`QuartConz/ps5-pro-viola-bluetooth`).
  - **NXP IW620 Wi-Fi (`ps5-linux-mwifiex`):** Needs 128-byte DMA padding, TX TID remapping, and `ps5_rest_fw_delay_ms=10000` on S3 resume.
  - **USB Write Freeze (`ps5-linux-dma-bounce-fix`):** Root cause is MCE Bank 45 (`IPID 0x0002002e_0000000d`, AMD Data Fabric Coherent Station deferred write refusal) — fixed by confining xHCI DMA to `swiotlb`.
  - **ROCm 7.1 (`LEE-CHENYU/ps5-rocm`):** Native Oberon `gfx1013` (`36` CUs, `12 GiB` GTT) with BC-250 TLB-flush fixes + `BUILD_OFFLOAD_COMPRESS=OFF`.
  - **Pre-flight OS settings:** Disable HDCP, disable HDMI Device Link, enable USB Power in Rest Mode = Always.

---

## 2. Saves, Stores, Official Patches & `app.db` Schemas
- **Save Integrity (`garlic-savemgr`, `MacheteSVG`, `Save-Mounter`):**
  - Never overwrite `sce_sys` blindly; preserve native `SAVEDATA_BLOCKS` on fresh imports and log SFO readback mismatches.
  - Foreign PS5 saves cannot be re-encrypted offline (SAMU root keys unreleased) -> requires mounted dummy injection. PS4 saves use Apollo-style resigning + `user_id` sanitization + `savedata.db` repair.
  - Auto-backup requires a **poll + settle delay** (`settle_seconds`) so saves aren't snapshotted mid-write.
- **`app.db` / `appinfo.db` Dual Schema (`PS5-TabShifter`):**
  - FW `5.00–10.xx` uses `field_list` arrays; FW `11.00–13.60` uses flat JSON across both `appinfo.db` and `app.db`.
  - Concept bitmasks: `1162` = Games, `2236` = Media; preserving category types (`0`, `61440`, `65536`) prevents **padlock icons**.
- **Official Patch Resolution (`knutwurst/ps5-patchdl`):**
  - PS4 `CUSA*`: `https://gs-sec.ww.np.dl.playstation.net/plo/np/<TID>/<HMAC>/<TID>-ver.xml` -> `manifest_url` JSON on **plain `http://gs2.ww.prod.dl.playstation.net`** (`pieces[].url`).
  - PS5 `PPSA*`: `https://prosperopatches.com/<TID>` (`data-key` / `'key'`) -> `POST /api/internal/loadpatches`.
  - Always check `system_ver` / `required_firmware` against running console FW (note PS4 `system_ver <= 0x13520000` does not block PS5, while `> 0x13520000` is a PS5 FW requirement).

---

## 3. Crash Diagnostics & Foreground Detection
- **`griches/PS5_DevTools`:** Attach debugger to homebrew -> capture signal, fault VA, all-thread registers/backtraces, loaded modules, pre-crash memory ring -> hand crash back to OS -> match code hash against host ELFs for symbolication.
- **`StonedModder/ps-game-state-lib`:** True foreground vs suspended game state comes from **`kern.msgbuf`** (`VideoOut: shared (pid=... appId=...)` + `SetControllerFocus(<appId>)` vs `SetControllerFocus(0x00000007)` / `suspendApp()`).
- **`s0liton/RommPS`:** One-click anonymized diagnostic bundle scrubbing server URLs, usernames, tokens, and IPs.
