<p align="center">
  <img src="source/bootstrapper/assets/maxhen_sicon.png" alt="MaxHEN" height="140" width="140"/>
</p>

<h1 align="center">MaxHEN</h1>

<p align="center">
  <b>An all-in-one HEN, ShellUI Toolbox &amp; WebUI Studio for PlayStation 5 and PlayStation 4</b>
</p>

<p align="center">
  <a href="README_ZH.md">简体中文</a>
  ·
  <b>English</b>
</p>

<p align="center">
  <a href="https://github.com/EzioRamesha/MaxHEN/releases/latest"><img src="https://img.shields.io/github/v/release/EzioRamesha/MaxHEN?color=e11d48&label=Release&style=flat-square" alt="Latest Release"/></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg?style=flat-square" alt="License"/></a>
  <img src="https://img.shields.io/badge/Platform-PS5%20%26%20PS4-003791?style=flat-square&logo=playstation" alt="PlayStation 5 & 4"/>
  <img src="https://img.shields.io/badge/WebUI%20Studio-%3A9080-7C3AED?style=flat-square" alt="WebUI Studio :9080"/>
  <img src="https://img.shields.io/badge/C%2FC%2B%2B-00599C?style=flat-square&logo=cplusplus&logoColor=white" alt="C/C++"/>
  <img src="https://img.shields.io/badge/Build-CMake-064F8C?style=flat-square&logo=cmake" alt="CMake"/>
</p>

<p align="center">
  <b><a href="#why-maxhen">Why MaxHEN?</a></b>
  ·
  <b><a href="#features">Features</a></b>
  ·
  <b><a href="#shortcuts--controls">Shortcuts</a></b>
  ·
  <b><a href="#run">Run</a></b>
  ·
  <b><a href="#detailed-user-guide-maxhen-studio-9080--toolbox">User Guide</a></b>
  ·
  <b><a href="#configuration">Configuration</a></b>
  ·
  <b><a href="#credits--references">Credits</a></b>
</p>

---

<p align="center">
  <b>MaxHEN</b> (by <b>Ezio/Ramesh</b>) is a next-generation, unified homebrew stack for both <b>PS5</b> (<code>MaxHEN.elf</code>) and <b>PS4</b> (<code>MaxHEN-PS4.elf</code>).<br/>
  One payload prepares the console, injects the ShellUI Toolbox &amp; Quick Menu, launches the built-in <b>WebUI Studio (:9080)</b>,<br/>
  and runs live customizable overlays, Remote Music + 8-Channel Music Focus Mode, adaptive cooling, cheats, plugins, and servers.
</p>

<br>

# Why MaxHEN?

Most console HENs force you to choose between a lightweight payload with almost no UI, or a heavy monolith where a single crash takes down the whole system. **MaxHEN** was built to combine the best ideas from **etaHEN**, **nexHEN**, and **GoldHEN** — and go even further:

1. **One Unified Ecosystem for Both PS5 & PS4**
   - Every GitHub Release publishes **`MaxHEN.elf` (PS5)** and **`MaxHEN-PS4.elf` (PS4, 5.05–13.00)** side by side with a unified `payloads.json`, sharing the same `config.ini`, WebUI Studio (`:9080`), and core libraries.
2. **Built-in WebUI Studio (`http://<Console-IP>:9080/`) — Zero PC Software Required**
   - Control your PS5 or PS4 from any phone, tablet, or browser on your LAN: drag-and-drop **Remote PKG Installer** (native AppInstUtil on PS5, native BGFT on PS4, plus auto-delete after install), **Full File Manager** (browse, copy, move, edit, upload, zip, save & DB backup), **Live Telemetry & Temp Sparkline**, **Live `config.ini` Editor**, **Klog Streamer**, and **Payload/Plugin/Cheat control**.
3. **Remote Music Player + True 8-Channel Music Focus Mode**
   - Stream MP3/FLAC/WAV directly from your phone or PC browser to your PS5/PS4 TV/HDMI audio with a **10-band EQ**, spectrum visualizer, album art & now-playing display, and **true 8-channel (`0xff`) Home/Game-tile BGM muting** inside `SceShellUI` (`:9081`) so game-tile music never clashes with your tracks.
4. **Intelligent Auto-Adaptive PS4 Fan Controller (No More Jet-Engine Pulsing)**
   - Standard PS4 fan tools send a raw/truncated threshold that turns the PS4 Syscon into an aggressive **0% ↔ 100% on/off switch** when holding low targets like `60°C`.
   - MaxHEN uses proper **28-byte `/dev/icc_fan` `GET-modify-SET`** (preserving Sony's internal Syscon PID/ramp bytes) paired with an **EMA temperature filter**, **thermal velocity (`dT/dt`) prediction**, **4-zone adaptive speed bands (Slow → Medium → Fast → Max)**, **2°C hysteresis**, and an **acoustic slew-rate limiter** — keeping your PS4 cool and whisper-smooth.
5. **Full `nexHEN`-Style Live Overlay Customization & Services Supervisor**
   - Customize your in-game monitor bar live from **Toolbox** or **WebUI `:9080`**: **Label RGB**, **Value RGB**, **Background RGB & Opacity**, **°C / °F**, **Font Size**, **Edge/Align/Offsets**, and per-metric toggles (`FPS`, `CPU`, `GPU/SoC`, `RAM`, `Fan %`, `IP`, `Uptime`).
   - Toggle optional servers (`ftpsrv :2121`, `klogsrv :3232`, `binsrv :9090`, `shsrv :2323`, `gdbsrv :2159`, `rpcsrv :733`) directly from **Toolbox → Network → Services & Servers** or WebUI.
6. **Crash-Isolated Architecture & Verified CI**
   - Critical daemon (`daemon.elf`), utility daemon (`util.elf`), and `SceShellUI` hooks run separated with automatic **Rest Mode recovery**. Every release is built in CI for both PS5 and PS4 and validated by an automated host unit test suite.

<br>

# Features

### 📦 Packages, Backporting & Downloads

| Feature | PS5 (`MaxHEN.elf`) | PS4 (`MaxHEN-PS4.bin`) |
| --- | :---: | :---: |
| **Remote PKG Installer** — Drag-and-drop, Loopback HTTP `AppInstUtil`, Native BGFT, Live Status Polling, Redirect & `?.pkg` URL Support, Auto-Delete | ✅ (AppInstUtil) | ✅ (Native BGFT) |
| **Background Download Queue** — Multi-URL Queue, **Gofile / AkiraBox / VikingFile** Resolvers, Speed Limit, Boot Auto-Resume & Auto-Install | ✅ | ✅ |
| **PKG Tools** — Verifier, Extractor, Content Preview, Auto-Renamer (Title/Version), SDK/FW Inspector & Folder Installer | ✅ | ✅ |
| **Universal PS5 Backport Engine** — ELF/FSELF `PT_SCE_PROCPARAM` / `PT_SCE_MODULE_PARAM` / `.sceversion` & `param.json` Downgrade + `.bps` Patcher | ✅ | N/A |
| **PS5 FPKG Builder (`\x7FFIH`)** — Streaming Builder from Folders/FPKGs/Images, Cross-Drive Smart Staging, `Auto-Sign ELF` & `Auto-Keystone` | ✅ | N/A |

### 📂 File Manager, Storage & Console Bridge

| Feature | PS5 (`MaxHEN.elf`) | PS4 (`MaxHEN-PS4.bin`) |
| --- | :---: | :---: |
| **All-in-One File Manager (`ps5upload`-style)** — 4 MB Resumable Chunked Upload, **Folder Upload**, Serialized Multi-File Progress, 3x Retry, Speed/ETA | ✅ | ✅ |
| **Built-In NTFS R/W & Direct PKG Install** — Browse, Copy, Move & Install `.pkg` directly from `ntfs0:/` with zero extra payloads | ✅ | ✅ |
| **Archive, Edit & Inspect** — Live `.zip` / `.7z` / `.rar` / `.tar` Progress & Cancel, Text/Config Editor, Hex Viewer & `chmod` | ✅ | ✅ |
| **PS4 ↔ PS5 Console Bridge** — Auto-Scan LAN (`:9080`), Side-by-Side Internal/External Explorer, Batch Push/Pull, Peer PKG Install & Screen Peek | ✅ | ✅ |
| **Storage & DB Tools** — Storage Analyzer, Orphan Cleaner, 16 MB Read/Write Disk Benchmark, USB Safe Eject & System `app.db` Backup/Restore | ✅ | ✅ |

### 💾 Saves, Cloud, Media & Music

| Feature | PS5 (`MaxHEN.elf`) | PS4 (`MaxHEN-PS4.bin`) |
| --- | :---: | :---: |
| **Save Data Manager & Auto Save Vault** — Auto-backup on exit, Auto-restore on reinstall, **PS4 → PS5 Save Importer**, Save `param.sfo` Re-Signer | ✅ | ✅ |
| **Google Drive Cloud Save Backup** — Streaming `uploadType=resumable` for large PS5/PS4 saves & auto-sync | ✅ | ✅ |
| **Remote Music Player + 8-Channel Focus Mode** — `:9081` HDMI MP3/FLAC/WAV streaming, 10-band EQ, Visualizer, Album Art & BGM mute | ✅ | ✅ |
| **Media Capture Browser & Exporter** — `/user/av_contents` inline screenshot & `.webm`/`.mp4` preview, bulk `.zip` & delete | ✅ | ✅ |
| **Trophy Manager** — Local Trophy Backup, Restore & Delete | ✅ | ✅ |

### 🎮 Games, Cheats, Patches & Plugins

| Feature | PS5 (`MaxHEN.elf`) | PS4 (`MaxHEN-PS4.bin`) |
| --- | :---: | :---: |
| **Live Memory Scanner & AOB** — Scalar (`u8`–`f64`) + Wildcard AOB (`??`), Freeze, 1-Click JSON Export & **Cross-Version Cheat Auto-Adopter** | ✅ | ✅ |
| **Community Cheats & XML Patches** — JSON / SHN / MC4 / ShnExt + `PS-Game-Patch` XML (`mask` / `mask_jump32`), 1-Click GitHub/Mirror Repo Sync | ✅ | ✅ |
| **Games, Dumper & PS4Mount** — Per-Game Auto Profiles, Offline Playtime Tracker, Built-In Game Dumper, Custom Cover Art (`DDS`) & **PS4Mount** integration | ✅ | ✅ (No PS4Mount) |
| **PRX / SPRX Plugin Manager & Payload Loader** — Auto-execute permissions, on-console FSELF signing, Payload Store & `/data/pldmgr/payloads` | ✅ | ✅ |
| **Forced 120Hz Output & HFR/VRR Unlock** — Game-profile & global 120Hz/HFR/VRR patching | ✅ | N/A |

### 🌡️ Cooling, Streaming, Watchdog & System Control

| Feature | PS5 (`MaxHEN.elf`) | PS4 (`MaxHEN-PS4.bin`) |
| --- | :---: | :---: |
| **Cooling Center & BAPM Telemetry** — Interactive Fan Curve SVG, Presets, Fan Guard, Night Mode, Self-Test & **PS4 28-byte Adaptive Syscon Servo** | ✅ | ✅ |
| **Live Overlay & Theme Engine** — Live RGB Label/Value/BG, Opacity, °C/°F, Font Size, Edge/Align/Offsets, Hero Accent Sync & Multi-Language i18n | ✅ | ✅ |
| **Live Screen Streaming (`PBS / Avcap2 :7520`)** — Embedded WebUI Stream, Quality Profiles (`1080p`), OBS `video.h264` URL & Screen Peek | ✅ | ✅ |
| **Multi-Signal Crash & Freeze Watchdog** — VFS deadlock, GPU hang, ShellUI/game freeze & `ppr_pfs_unmount()` / `0x80020010` detection + Crash Blackbox | ✅ | ✅ |
| **Live `klog` Terminal, Diagnostics & Metrics** — Severity filters, 1-click Diag ZIP, LAN DL/UL Speedtest & Prometheus `/metrics` | ✅ | ✅ |
| **Home Screen, Account & Remote Play** — Folders, Title IDs, Top-Nav Profiles, PSN Tile Hiding, Account Activation (NP Fake Sign-In) & Remote Play Pairing | ✅ | ✅ |
| **Services, Networking & QoL** — `ftpsrv`, `klogsrv`, `binsrv`, `shsrv`, `gdbsrv`, `rpcsrv`, Direct Ethernet (`10.55.0.2/30`), Brave-Style Ad-Blocking Browser, Auto-Updater, `99.99` Spoof, Hush Recording, Auto-Pause `kstuff`, Auto NTP, Disc QoL, Browser Fullscreen (`1920×1080`), USB-C/DP, Kill Game, Restart ShellUI, Emergency Poweroff/Reboot, Live `config.ini` Editor | ✅ | ✅ |
| **LZMA-Compressed PS4 Flat-BIN (`MaxHEN-PS4.bin`) & Auto `kstuff-ng` Injector** | ✅ (`kstuff-ng`) | ✅ (`MaxHEN-PS4.bin`) |

# Shortcuts & Controls

| Shortcut (Hold ~600ms) | Action | Platform |
| --- | --- | --- |
| **`L1 + R1 + OPTIONS`** | Open **MaxHEN In-Game Quick Menu** | PS5 & PS4 |
| **`L1 + R1 + TRIANGLE`** | Toggle **Music Focus Mode** (8-Channel Home/Game BGM Mute) | PS4 |
| **`L1 + R1 + SQUARE`** | Instant **Live APU Temp & Fan % Telemetry Toast** | PS4 |
| Custom Toolbox / Cheats shortcuts | Configurable in **Toolbox → Preferences** (`L2+R3`, `R3+L3`, `L2+Triangle`, `Long Options`) | PS5 |

<br>

# Run

### PS5 (`MaxHEN.elf`)

1. Run your PS5 kernel exploit and start an external [PS5 `elfldr`](https://github.com/ps5-payload-dev/elfldr) on port **9021**.
2. Send **`MaxHEN.elf`** to port **9021**. *(If `kstuff` is not loaded yet, MaxHEN can auto-fetch and inject the latest `EchoStretch/kstuff-ng` via **Toolbox → Payloads / Payload Store**).*
3. Open **PS5 Settings → ★ MaxHEN Toolbox** (which displays a scannable **QR Code** in the Hero Dashboard), or open **`http://<PS5-IP>:9080/`** in any browser on your LAN.

```text
MaxHEN.elf → bootstrapper → max_elfldr.elf (:9020) → util.elf → daemon.elf → ShellUI Toolbox + WebUI (:9080)
```

---

# Detailed User Guide (MaxHEN Studio `:9080` & Toolbox)

### 1. Mobile PWA, QR Connect, Shortcuts & Lock-Screen Keep-Alive
- **Phone / Tablet:** Scan the **QR Code** shown in the **Toolbox Hero Dashboard** on your TV to open `http://<Console-IP>:9080/`. Tap **📌 Shortcut** in the top bar (or *Add to Home Screen*) to install MaxHEN Studio as a standalone app.
- **On Console:** Click **🖥️ Open on PS5** inside the **🌐 Browser** tab to launch the console browser shortcut.
- **Lock-Screen Background Streaming (`🎵 Remote Music`):** Uses an in-memory silent audio keep-alive + `navigator.mediaSession` lock-screen controls (Play/Pause/Next/Prev + Album Art) and automatic `AudioContext` resume so mobile browsers keep streaming music to your PS5/PS4 with the screen locked.
- **Screen-Off Safe Transfers (`📦 Remote PKG` & `📂 File Manager`):**
  - **Console-Side Transfers (100% Screen-Off Safe):** HTTP URL installs, Background Download Queue, Console Bridge (`Push`/`Pull`), NTFS transfers, and PKG installation all run inside the **PS5/PS4 daemon** — you can lock or turn off your phone and they finish in the background.
  - **Browser-Side Uploads:** `navigator.wakeLock` keeps your phone awake during uploads, and the background keep-alive helps Android Chrome/Edge keep uploading if manually locked. If iOS Safari suspends a manual lock during a large File Manager upload (`> 4 MB`), re-selecting the file automatically **resumes from the exact byte offset** where it stopped.

### 2. Remote PKG & Background Download Queue (`📦 Remote PKG`)
- **Direct HTTP Streaming:** Drag & drop `.pkg` files or paste an `http://` LAN URL — MaxHEN streams directly via `AppInstUtil` (PS5) or `BGFT` (PS4).
- **Multi-URL Download Queue:** Paste multiple `http://` links (including **Gofile**, **AkiraBox**, and **VikingFile** links with automatic redirect & `?.pkg` resolution) into **📥 Background Download Queue**, set an optional speed limit, check **Auto-Install PKGs**, and click **Add to Queue** to download and install sequentially in the background (with automatic boot resume). Live PKG install status (`started`, `downloading`, `installing`, `playable`, `installed`, `error`) is polled in real time.

### 3. All-in-One File Manager (`📂 File Manager`) — `ps5upload` Resume + NTFS Support
- **Resumable 4 MB Chunked Uploads:** Files `> 4 MB` automatically upload in 4 MB chunks with `statvfs` free-space pre-checks, 3x automatic retry on dropped connections, resume from partial size, live MB/s + ETA, and full **folder upload** support.
- **Built-In NTFS USB Drive Support (Zero Extra Payloads):**
  1. Plug in any **NTFS** formatted USB drive or HDD.
  2. Click **💽 Scan NTFS** in File Manager — `ntfs0:/` (`NTFS: <Label>`) appears right alongside `/data`, `/user`, and `/mnt/usb0`.
  3. **Direct NTFS PKG Install:** Click **📦 Install** on any `.pkg` inside `ntfs0:/...` to stream and install directly to internal storage without copying twice.
  4. **Copy / Move Across Drives:** Turn on **⇄ Dual Pane**, open `ntfs0:/` in one pane and `/data` or `/mnt/usb0` in the other, select files/folders, and click **📋 Copy → Other** or **✂️ Move → Other**.

### 4. PS4 ↔ PS5 Console Bridge (`🌉 Bridge` & Dual-Pane File Manager)
- **Auto-Discover Consoles:** Open **🌉 Bridge** and click **🔍 Auto-Scan LAN** to find all PS4 and PS5 consoles running MaxHEN on your network (`:9080`), or enter the peer IP and save a nickname.
- **Side-by-Side Internal & External Access:** Click **📂 Side-by-Side File Bridge** to browse your console on the Left Pane and the Peer Console's internal (`/data`, `/user`) + external (`/mnt/usb0`, `/mnt/ext0`) drives on the Right Pane.
- **Direct Console-to-Console Transfers:** Use **🌉 → Peer**, **🌉 ← Pull**, or **🌉 Transfer Selected** to move files/folders directly between PS4 and PS5 without a PC, or **📦 Find Peer PKGs** to install a `.pkg` hosted on your other console.

### 5. Save Data Manager & Auto Cloud-Style Save Vault (`💾 Saves`)
- **Auto Cloud-Style Save Vault:** MaxHEN automatically snapshots `/user/home/*/savedata/*` into `/data/MaxHEN/save_vault/` on startup and whenever a game exits. If you delete a game and later reinstall it (via **PKG**, **`ps4mount`**, or **folder mount**), launching it automatically restores your backed-up save!
- **Live Save Management:** Filter by User UID or Title ID (`CUSA`/`PPSA`), **☁️ Backup to Vault**, **👥 Copy to another User**, or **🗑️ Delete live save** (while keeping the Vault backup).
- **PS4 → PS5 Save Importer:** Plug in a USB drive containing PS4 saves (`/PS4/SAVEDATA/...` or MaxHEN backups) and click **🔍 Scan USB PS4 Saves**, or upload a `.zip` and click **📥 Restore to PS5**.

### 6. Live Memory Scanner, AOB & Cross-Version Cheat Auto-Adopter (`🎮 Cheats & Patches`)
- **Value Scanner:** Scan `u8`/`u16`/`u32`/`u64`/`f32`/`f64` values (`Initial Scan` → `Changed` / `Unchanged` / `Increased` / `Decreased`), write/freeze values (auto-cleared safely on game exit), and click **Export JSON** to save as a reusable cheat.
- **Wildcard AOB Scanner:** Enter byte signatures with `??` wildcards (e.g. `48 8B ?? ?? 89 43 10`) and click **🧬 AOB Scan**.
- **🧬 Auto-Adopt Cheats:** Click **🧬 Adopt** on any `.json` cheat file from another game version/region to automatically relocate its offsets to the currently running game's `eboot.bin`.
- **1-Click Community Repo Sync:** Sync both **Cheats** and **60/120FPS / Resolution XML Patches** directly from Toolbox or WebUI.

### 7. Brave-Style Tabbed Ad-Blocking Browser (`🌐 Browser`)
- Browse `http://` LAN/web pages in multiple tabs with **Speed-Dial Bookmarks** (`⭐`), **🛡️ Brave Shields** (blocks ad/tracker domains, ad `<script>`/`<iframe>` tags, and `window.open` popup hijacks with a live counter), and 1-click handoff of `.pkg`/`.elf`/`.zip` links to the Background Download Queue.

### 8. Game Dumper, Profiles, Playtime, Logs & Storage Tools
- **Game Dumper, Profiles, Playtime & Custom Art (`🕹️ Games` & Game Options Menu):** Dump running games to USB/local storage with live progress, view offline **Playtime**, upload custom game cover art (auto-encoded to **DDS**), manage **PS4Mount** games, and configure **Per-Game Auto Profiles** (FPS overlay, 120Hz/VRR, Fan temp) that apply on launch and restore on exit.
- **Live `klog`, Crash Blackbox & Diagnostics (`📜 Logs`):** Stream `/dev/klog` with severity filters (`Errors & Panics`, `kstuff`, `ShellCore/UI`); panics/faults auto-save 32 KB blackbox snapshots to `/data/MaxHEN/crashes/`, plus 1-click **Diagnostics ZIP** export and Prometheus `/metrics`.
- **Storage, DB, PKG & Remote Console Tools (`🔌 Payloads & Plugins` / `⚙️ Console Settings`):** Inspect free space & orphan temp files, run a **16 MB Read/Write Disk Benchmark** and **LAN DL/UL Speedtest**, backup/restore **System DB (`app.db`)**, verify/extract/auto-rename/inspect **PKG SDK/FW**, re-sign save `param.sfo`, backup/restore/remove local **🏆 Trophies**, trigger **Kill Game**, **Restart ShellUI**, **Custom Toast**, **Emergency Reboot/Poweroff**, and **Auto-Power After Task**.

### 9. Universal PS5 Backport Engine, FPKG Builder, Cooling Center & Cloud Backup
- **Universal PS5 Backport Engine & PKG Builder (`📦 Remote PKG` / `🧰 PKG Builder`):** Inspect and downgrade `PT_SCE_PROCPARAM` / `PT_SCE_MODULE_PARAM` / `.sceversion` / `sce_sys/param.json` (plus `.bps` binary patching), and build streaming PS5 FPKGs (`\x7FFIH`) from folders, FPKGs, or plaintext images with cross-drive smart staging and `Auto-Sign ELF` / `Auto-Keystone`.
- **Dedicated Cooling Center (`🌡️ Cooling`):** Interactive live fan curve SVG, presets, BAPM telemetry, fan guard, night mode, and self-test.
- **Google Drive Cloud Save Backup (`💾 Saves`):** Stream full save backups (including large 80 MB+ PS5 saves) directly to Google Drive via resumable uploads (`uploadType=resumable`).
- **Media Capture Browser (`🖼️ Media`) & Direct Ethernet (`10.55.0.2/30`):** Preview screenshots and `.webm`/`.mp4` captures inline, bulk-zip captures, safely eject USB drives, activate accounts offline (NP Fake Sign-In), and transfer over Direct Ethernet.
- **Live Screen & Streaming (`📺 Screen`):** Start/stop the built-in **PBS (`Avcap2`)** live video stream on port **`:7520`** (selectable profile such as `1080p`, embedded WebUI player, and 1-click **OBS `video.h264` URL** copy), plus live Screen Peek (`/api/screen/latest`).
- **Folder Upload & Live Progress (`📂 File Manager`):** Upload entire folders (`📁 Upload Folder`), serialize multi-file uploads without overlapping progress bars, watch live per-chunk `.zip` extraction progress with mid-file Cancel, edit text/config files, inspect binary files in the Hex Viewer, and monitor live PKG install status.
- **Auto-Updater, Freeze Watchdog & Console Tweaks (`⚙️ Console Settings` / `🎨 Themes & UI`):** Pull and apply GitHub releases in 1 click, monitor system health with the multi-signal crash/freeze watchdog, customize Home Folders / Top-Nav Profiles / custom DDS icons, toggle FW `99.99` Spoof, Hush Recording, Auto-Pause `kstuff`, Auto NTP Clock Sync, Disc QoL, Browser Fullscreen (`1920×1080`), USB-C/DP Service, and edit `config.ini` live.

### PS4 (`MaxHEN-PS4.elf`, FW 5.05–13.00)

1. Run your PS4 kernel exploit (e.g. GoldHEN / PPPwn / WebKit + `elfldr` on port **9021**).
2. Send **`MaxHEN-PS4.elf`** to port **9021** — it stages and starts both `daemon.elf` and `shellui.elf` automatically.
3. Open **`http://<PS4-IP>:9080/`** in any browser for WebUI Studio, Remote PKG Installer (native BGFT), Remote Music, Adaptive Fan Control, and Services.

### Optional Payload Servers (`/data/MaxHEN/services/`)

Place any optional `ps5-payload-dev` / `ps4-payload-dev` server ELFs (`ftpsrv.elf`, `binldr.elf`, `shsrv.elf`, `gdbsrv.elf`, `rpcsrv.elf`) in `/data/MaxHEN/services/` (or `/data/MaxHEN/payloads/`), then toggle them live from **MaxHEN Toolbox → Network → Services & Servers** or **WebUI Studio `:9080`**.

### External Plugins (PS5)

### FTP server

FTP is provided by the separate
[`maxHEN-ftpsrv-plugin`](https://github.com/EzioRamesha/maxHEN-ftpsrv-plugin).
Install it as `/data/MaxHEN/plugins/FTPS00001.elf`; MaxHEN discovers and
starts the plugin, and its dynamic settings page provides enable, port, and
restart controls. The plugin retains upstream `ftpsrv` commands such as
`KILL`, `SELF`, `SCHK`, `MTRW`, and `AUTHID` where supported.

### ShadowMount+

ShadowMount+ is provided by the optional external
[`maxHEN-shadowmountplus-plugin`](https://github.com/EzioRamesha/maxHEN-shadowmountplus-plugin).
Install its descriptor-bearing ELF under `/data/MaxHEN/plugins/`; the daemon
then owns discovery, start, stop, replacement, and removal. Its dynamic
page provides an immediate scan action. The plugin requires your own `kstuff` and keeps
its own options under `/data/shadowmount/config.ini`.

### DPI (network package installer)

DPI v2 is provided by the optional external
[`maxHEN-dpiv2-plugin`](https://github.com/EzioRamesha/maxHEN-dpiv2-plugin).
Install it as `/data/MaxHEN/plugins/DPIV00001.elf`; MaxHEN discovers and
starts it, and its dynamic settings page provides enable, API port, WebUI port,
and restart controls. The browser remains the installer interface, including
chunked uploads, queue management, staged-file reuse, and SSE progress. The
default WebUI URL is `http://<console>:12800`.

### Remote Play

Remote Play pairing is available from **Toolbox → Network → Remote Play**.
The current account must already be activated. If it is not, MaxHEN blocks
the Remote Play page and directs you to **Toolbox → Account → Account
activation**. Once the account is activated, MaxHEN enables the Remote Play
registry setting and displays the pairing PIN. Enter that PIN in the official
Remote Play client while the page is open; MaxHEN uses the native PS5 Remote
Play service to confirm the registered device.

The feature provides pairing and registration only. Video streaming and client
transport remain handled by Sony's native Remote Play service.

### Payloads

Place standalone payloads in:

```text
/data/MaxHEN/payloads/
```

Only plain `.elf` files are supported. Auto-start can be turned on in the Toolbox;
MaxHEN remembers that choice with a matching `.auto_start` file next to the ELF.

All `.elf` filenames use the same Payload page, loader, and auto-start flow. A
recorded running instance is left running by later launch and auto-start
requests. MaxHEN plugins are a separate category and belong in
`/data/MaxHEN/plugins/`.

### Cheats

Put cheat files in one directory. Names are `TITLEID_VERSION`, with an
optional process and 8-hex source ID:

```text
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].json
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].shn
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].mc4
/data/MaxHEN/cheats/<TITLE_ID>_<VERSION>[_<PROCESS>][_<SOURCE_ID>].ShnExt
```

`PROCESS` is optional. `SOURCE_ID` is a stable physical-source discriminator.
MaxHEN loads every compatible source for the title/version/process, so
independent JSON, SHN, MC4, and ShnExt files can coexist. A source with an
explicit process is only used for that process; a source without one is generic.

Cheats load from disk. If a file changes, MaxHEN reloads it without restarting the whole stack.

`DOWNLOAD_CHEATS` downloads a cheat catalog ZIP over HTTPS (GitHub or cnb.cool), extracts the `cheats/` tree, and copies `json/`, `shn/`, and `mc4/` files into this directory with their original names. `[cheats] mirror=auto` uses cnb.cool when the UI/system language is Simplified Chinese, otherwise GitHub.

### Game Patches (XML)

Game patches are intentionally separated from Cheats because their lifecycles differ: cheats only live while a game is running, whereas XML patches are pre-configured per title and applied automatically as soon as the game starts.

Place Illusion `PS-Game-Patch` XML files in:

```text
/data/MaxHEN/patches/xml/<TITLE_ID>.xml
/data/MaxHEN/patches/xml/<TITLE_ID>_<VERSION>.xml
```

You can also import `.xml` files into `/user/data/MaxHEN/patches/xml/` through the built-in File Browser. Persistent per-game toggle state is stored in `/data/MaxHEN/patches/state/<TITLE_ID>.json`. Online XML catalog sync is not included.

Open **Toolbox → Game → Game Patches (XML)** or press `Options` on a game tile on the PS5 home screen (**★ MaxHEN Game Patches**) to browse installed XML patches, pre-toggle patches before launching a title, or toggle patches live while a game is running.

XML patches match active `TitleID` and `AppVer` metadata (comma-separated versions and `AppVer="mask"` are supported). Direct addresses are resolved relative to `ImageBase` (default `0x00400000`) and `AppElf`. Supported types are `byte`, `bytes16`, `bytes32`, `bytes64`, `bytes` (up to 1024 bytes), `float32`, `float64`, `utf8`, and `utf16`, plus pattern types `mask` and `mask_jump32` (two-digit hex pairs with `?`/`??` wildcards, signed `Offset`, and `Size` >= 5 for `mask_jump32`). Both the source pattern and exact `Target` code-cave signature in `mask_jump32` must resolve uniquely in executable ranges. Integer literals accept decimal, `0x`/`#`/`$`-prefixed hex, and unprefixed hex literals used in `PS-Game-Patch` XMLs; strings support `\n`, `\t`, `\r`, `\0`, `\\`, and `\xHH` escapes. Disabling a patch restores the original bytes captured before enabling (refusing to overwrite if live memory was modified elsewhere).

For example, a `CUSA00001_01.00.xml` file can contain:

```xml
<Patch>
  <TitleID><ID>CUSA00001</ID></TitleID>
  <Metadata Name="Example 60 FPS" AppVer="01.00" AppElf="eboot.bin">
    <PatchList>
      <Line Type="bytes32" Address="0x00412345" Value="0x00000001"/>
    </PatchList>
  </Metadata>
</Patch>
```

<br>

# Build

### Dependencies

| Dependency | Purpose |
| --- | --- |
| [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk) | Prospero compiler, target headers, runtime, and CMake wrapper |
| CMake 3.20+ and Ninja | Configure and build the payload graph |
| Clang / LLVM | Compile the `x86_64-sie-ps5` targets |
| Python 3 | Generate i18n catalogs and LZMA-pack the bootstrapper |
| `rsvg-convert` or ImageMagick | Rasterize SVG menu icons |
| Git | Check out the source tree |

### Full build

```shell
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
./scripts/build.sh --jobs 8
```

The script configures the project and builds the embed chain in the required
order. kstuff is not downloaded or embedded.

For the reproducible Docker build:

```shell
docker compose build maxhen-build
docker compose run --rm maxhen-build
```

### Common options

| Option | Description |
| --- | --- |
| `--build-type Debug\|Release` | Select the CMake build type |
| `--build-dir <path>` | Override the default `build/` directory |
| `--cache-dir <path>` | Override `.cache/dependencies/` |
| `--stub-missing` | Accepted for compatibility; no external ELF is staged |
| `--skip-unpacker` | Stop after building the bootstrapper |

Run `./scripts/build.sh --help` for the complete option list.

### Outputs

| Path | Description |
| --- | --- |
| `build/bin/MaxHEN.elf` | Final payload sent to the console |
| `build/bin/bootstrapper.elf` | Uncompressed bootstrapper |
| `build/bin/bootstrapper.elf.lzma` | Bootstrapper embedded by the final payload |
| `build/bin/daemon.elf` | Critical daemon |
| `build/bin/util.elf` | Utility daemon |
| `build/bin/shellui.elf` | Toolbox injection payload |
| `build/lib/*.a` | In-tree static libraries |

Build outputs stay in `build/`. Downloads are cached in `.cache/dependencies/`.
Nothing is written back into `source/`.

### Tests

Host tests cover settings, IPC, payload helpers, cheat parsers, relocation,
Toolbox routing, and shared platform code:

```shell
make -C source/util/tests clean
make -C source/util/tests test -j8
```

Linking the host tests needs Keystone (auto-detected via `pkg-config` or
`/opt/homebrew`, `/usr/local`, `/usr`; override with `KEYSTONE_PREFIX=...`).
On Linux, run `scripts/install-libkqueue.sh` first. The distro `libkqueue`
package does not report a new file in a watched directory, so the
directory-watch tests fail.

<br>

# Configuration

MaxHEN reads and writes the same config in two places:

```text
/data/MaxHEN/config.ini
/user/data/MaxHEN/config.ini
```

Most options can be changed in the Toolbox. The format is
`schema_version=1`. If no file exists, MaxHEN writes a commented
default from [`config.ini.example`](config.ini.example).

The Custom PKG Installer stores comma-separated folders under `[pkg]` as
`pkg.search_paths` (scanned folders) and `pkg.quick_paths` (one-click preset
folders). Installation progress is shown by the PS5 system installer.
Firmware-specific package support still needs console validation.

| Key | Default | Values |
| --- | --- | --- |
| `meta.schema_version` | `1` | `1` |
| `toolbox.language` | `system` | `system`, `zh-Hans`, `zh-Hant`, `en`, `ja`, `ko`, `fr`, `de`, `it`, `es`, `pt-BR`, `pt-PT`, `pl`, `ru`, `ar`, `th`, `nl`, `fi`, `sv`, `da`, `no`, `tr`, `cs`, `hu`, `el`, `ro`, `vi`, `id`, `uk` |
| `pkg.search_paths` | `/data/MaxHEN/pkgs` | Comma-separated absolute `/data` or `/mnt` paths (up to 8) |
| `pkg.quick_paths` | `/data/MaxHEN/pkgs,/data/pkg,/data,/data/downloads` | Comma-separated preset shortcut paths (up to 8; empty disables shortcuts) |
| `startup.open_after_load` | `none` | `none`, `home_menu` |
| `home_screen.show_title_ids` | `false` | `true`, `false` |
| `game_menu.show_maxhen_options` | `true` | `true`, `false` |
| `display.force_120hz` | `false` | `true`, `false` |
| `rest_mode.resume_reinject_delay_seconds` | `10` | `0` through `255` seconds |
| `cheats.mirror` | `auto` | `auto`, `github`, `cnb` |
| `app_jailbreak.debug_notifications` | `false` | `true`, `false` |
| `cooling.fan_control` | `automatic` | `automatic`, `temperature_threshold` |
| `cooling.temperature_threshold_celsius` | `77` | `0` through `100` |
| `overlay.enabled` | `true` | `true`, `false` |
| `overlay.background` | `true` | `true`, `false` |
| `overlay.edge` | `top` | `top`, `bottom` |
| `overlay.align` | `center` | `left`, `center`, `right` |
| `overlay.font_size` | `medium` | `small`, `medium`, `large` |
| `overlay.order` | `fps,cpu,gpu,memory,ip,fan` | comma-separated `fps`, `cpu`, `gpu`, `memory`, `ip`, `fan` |
| `overlay.show_cpu` / `overlay.show_gpu` / `overlay.show_memory` / `overlay.show_fps` | `true` | `true`, `false` |
| `overlay.cpu_usage_mode` | `average` | `average`, `per_core` |
| `overlay.show_ip_address` / `overlay.show_fan_duty` / `overlay.show_uptime` | `false` | `true`, `false` |
| `overlay.fahrenheit` | `false` | `true`, `false` |
| `overlay.label_r` / `label_g` / `label_b` | `255` / `0` / `255` | `0`–`255` (RGB) |
| `overlay.value_r` / `value_g` / `value_b` | `255` / `255` / `255` | `0`–`255` (RGB) |
| `overlay.bg_r` / `bg_g` / `bg_b` / `bg_a` | `0` / `0` / `0` / `140` | `0`–`255` (RGBA) |
| `general.pkg_delete_after` / `disc_close_player` / `disc_eject` / `ntp_auto_sync` | `false` | `true`, `false` |
| `services.binsrv` / `ftpsrv` / `shsrv` / `gdbsrv` / `rpcsrv` | `true` (`binsrv`/`ftpsrv`), `false` (others) | `true`, `false` |
| `shortcuts.cheats_menu` | `off` | `off`, `r3_l3`, `l2_triangle`, `long_options`, `long_share`, `share` |
| `shortcuts.toolbox` | `off` | `off`, `l2_r3`, `long_share`, `share` |
| `shortcuts.quick_menu` | `0` | `0` (off), `1` (`L1+R1+Options`) |

### Runtime data

| Path | Purpose |
| --- | --- |
| `/data/MaxHEN/services/` | Optional server ELFs (`ftpsrv.elf`, `binldr.elf`, `shsrv.elf`, `gdbsrv.elf`, `rpcsrv.elf`) |
| `/data/MaxHEN/payloads/` | User payload ELFs |
| `/data/MaxHEN/plugins/` | Descriptor-bearing MaxHEN plugin ELFs |
| `/data/MaxHEN/cheats/` | Cheat files |
| `/data/MaxHEN/cheats_tmp/` | Temporary HTTPS ZIP and extraction files, cleaned after sync |
| `/data/MaxHEN/MaxHEN.log` | Main runtime log |
| `/data/MaxHEN/MaxHEN_crash.log` | Preserved daemon signal and backtrace log |
| `/data/MaxHEN/MaxHEN_util_daemon.log` | Utility daemon log |

<br>

# Host tools

| Tool | Purpose |
| --- | --- |
| [`scripts/daemon_log.py`](scripts/daemon_log.py) | Stream daemon logs; use [`scripts/capture_klog.py`](scripts/capture_klog.py) to capture kernel logs |
| [`scripts/shutdown_max.py`](scripts/shutdown_max.py) | Shut down the MaxHEN userland stack without killing `kstuff` |
| [`scripts/sync_dependencies.sh`](scripts/sync_dependencies.sh) | Fetch or build external payload inputs |

<br>

# Repository layout

```text
.
├── assets/                    Project artwork
├── docs/                      Architecture and technical notes
├── scripts/                   Build, dependency, and host-side helpers
├── source/                    In-tree PS5 sources
│   ├── bootstrapper/          Startup and embedded payload chain
│   ├── daemon/                Critical daemon and Toolbox injection
│   ├── util/                  Utility daemon, IPC, and cheats
│   ├── shellui/               Toolbox and ShellUI hooks
│   ├── i18n/                  Shared Toolbox / notification locale catalogs
│   ├── unpacker/              Final MaxHEN payload wrapper
│   ├── libmax_*/            Shared in-tree libraries
│   ├── common/                Shared low-level implementations
│   └── platform/ps5/stubs/    PS5 system-library link stubs
├── third_party/               External source and prebuilt archives
├── tools/                     Repository-side generators
├── build/                     Generated build outputs (ignored)
└── .cache/dependencies/       Downloaded external inputs (ignored)
```

See [the architecture document](docs/arch.md) for the complete module and IPC map.

<br>

# Troubleshooting

1. Before loading MaxHEN, make sure the external `elfldr` is reachable on port **9021**.
2. Make sure the payload was built for this firmware with a complete PS5 Payload SDK.
3. If the Toolbox does not appear, wait for `util → daemon` to finish and check the logs. Load your own kstuff before MaxHEN.
4. When you report a problem, include firmware, exploit host, SDK version, build type, logs, and steps to reproduce.

<br>

# Credits & References

**MaxHEN** is maintained by **Ezio/Ramesh** and stands on the shoulders of the PlayStation homebrew community:

### Special Thanks & Contributors
- **ItsJokerZz** ([nexHEN](https://github.com/ItsJokerZz/nexHEN)) — PS4/PS5 architecture, overlay customization, BGFT/Syscon fan reference & service supervisor inspiration
- **LightningMods** ([etaHEN](https://github.com/etaHEN/etaHEN)) — original etaHEN foundation & Toolbox architecture
- **EchoStretch** ([kstuff-ng](https://github.com/EchoStretch/kstuff-ng)) — next-gen `kstuff-ng` kernel patches & auto-injection payload
- **abcde6543** ([PS5-NTFS-BROWSER](https://github.com/abcde6543/PS5-NTFS-BROWSER)) — self-contained C11 NTFS read/write driver (`bdev`, `part`, `ntfs`, `ntfs_write`, `utf`) integrated into MaxHEN File Manager
- **phantomptr** ([ps5upload](https://github.com/phantomptr/ps5upload)) — inspiration for 4 MB resumable chunked uploads, `statvfs` free-space pre-checks, retry & speed/ETA UX
- **ps5-payload-dev / John Tornblom** ([ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk), [elfldr](https://github.com/ps5-payload-dev/elfldr), `ftpsrv`, `klogsrv`, `websrv`, `shsrv`) — SDK & core payload server ecosystem
- **SiSTRo** ([GoldHEN](https://github.com/GoldHEN/GoldHEN) / [OpenGoldHEN](https://github.com/EzioRamesha/opengoldhen)) — PS4 HEN architecture, cheat format & firmware offset references
- **Bucanero** ([Apollo Save Tool](https://github.com/bucanero/apollo-ps4)) — save management & PS4/PS5 save workflow inspiration
- **Scene Researchers & Developers:** Specter, Sleirsgoevy, earthonion, OSM (Master Odin), Flatz, qwertyoruiopz, fail0verflow, Kiwidog, ChendoChap, Drakmor, Buzzer-re, Znullptr, Al-Azif, BestPig, Sonic-Iso, zecoxao, SocraticBliss, Biorn1950, idc, Joonie, Vortex, red_prig, Kernel Panic, TheMagicalBlob, Niels Lohmann, Lee Thomason, kokke, Lasse Collin, Igor Pavlov, Tsuda Kageyu, Michael Maltsev, Andrey Unis, Vyacheslav Patkov, illusionyy, and all community testers.

### Open-Source References
`nexHEN` · `etaHEN` · `PS5-NTFS-BROWSER` · `ps5upload` · `kstuff-ng` · `OpenGoldHEN / GoldHEN` · `Apollo Save Tool` · `PS4-HEN` · `Orbis Toolbox` · `NineS` · `OpenOrbis` · `PS4/PS5 Payload SDK` · `elfldr` · `StubMaker` · `MinHook` · `miniz` · `keystone` · `cJSON` · `TinyXML-2` · `psdevwiki.com`

<br>

# Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

<br>

# License

This project is licensed under the [GNU General Public License v3.0](LICENSE).
Third-party components retain their respective licenses and notices.

> MaxHEN is an unofficial homebrew project and is not affiliated with Sony Interactive Entertainment.
> Use it only on hardware you own and at your own risk. No warranty is provided.
