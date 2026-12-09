<p align="center">
  <img src="assets/logo.png" alt="MaxHEN" height="128" width="128"/>
</p>

<p align="center">
  <b>MaxHEN</b><br/>
  An all-in-one HEN, Toolbox &amp; WebUI Studio for PlayStation 5 and PlayStation 4
</p>

<p align="center">
  <a href="README_ZH.md">简体中文</a>
  ·
  <b>English</b>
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
  <b><a href="#configuration">Configuration</a></b>
  ·
  <b><a href="#credits--references">Credits</a></b>
</p>

---

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg" alt="license"/></a>
  <img src="https://img.shields.io/badge/Platform-PlayStation%205%20%26%204-003791?style=flat&logo=playstation" alt="PlayStation 5 & 4"/>
  <img src="https://img.shields.io/badge/WebUI%20Studio-%3A9080-7C3AED?style=flat" alt="WebUI Studio :9080"/>
  <img src="https://img.shields.io/badge/C%2FC%2B%2B-00599C?style=flat&logo=cplusplus&logoColor=white" alt="C/C++"/>
  <img src="https://img.shields.io/badge/Build-CMake-064F8C?style=flat&logo=cmake" alt="CMake"/>
</p>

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

| Feature | PS5 (`MaxHEN.elf`) | PS4 (`MaxHEN-PS4.elf`) |
| --- | :---: | :---: |
| **WebUI Studio (`:9080`)** — Dashboard, File Manager, Media, Backup, Logs, Config | ✅ | ✅ |
| **Remote PKG Installer** (Drag-and-drop, HTTP URL, Auto-Delete After Install) | ✅ (AppInstUtil) | ✅ (Native BGFT) |
| **Remote Music Player + 8-Channel Music Focus Mode** (`:9081` HDMI audio + BGM mute + Album Art) | ✅ | ✅ |
| **Live Overlay Customization** (RGB Label/Value/BG, Opacity, °C/°F, Font Size, Position, Metrics) | ✅ | ✅ (Telemetry + Config) |
| **Fan Control** (Target Temp, Dynamic Fan Curve, PS4 Intelligent Auto-Adaptive Syscon Servo) | ✅ | ✅ (28-byte Adaptive) |
| **Services & Servers Supervisor** (`ftpsrv`, `klogsrv`, `binsrv`, `shsrv`, `gdbsrv`, `rpcsrv`) | ✅ | ✅ |
| **ShellUI Toolbox & In-Game Quick Menu (`L1+R1+Options`)** | ✅ | ✅ |
| **PRX / SPRX Plugin Manager & User Payload Loader** | ✅ | ✅ |
| **Cheat Engine (JSON/SHN/MC4/ShnExt) & XML Game Patches** | ✅ | 🚧 (DB & UI ready) |
| **Forced 120Hz Output & HFR/VRR Unlock** | ✅ | N/A |
| **Offline Remote Play Pairing, Rest Mode Recovery & App Jailbreak** | ✅ | ✅ (Rest Mode / JB) |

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
2. Load your own `kstuff`, then send **`MaxHEN.elf`** to port **9021**.
3. Open **PS5 Settings → ★ MaxHEN Toolbox**, or open **`http://<PS5-IP>:9080/`** in any browser on your LAN.

```text
MaxHEN.elf → bootstrapper → max_elfldr.elf (:9020) → util.elf → daemon.elf → ShellUI Toolbox + WebUI (:9080)
```

### PS4 (`MaxHEN-PS4.elf`, FW 5.05–13.00)

1. Run your PS4 kernel exploit (e.g. GoldHEN / PPPwn / WebKit + `elfldr` on port **9021**).
2. Send **`MaxHEN-PS4.elf`** to port **9021** — it stages and starts both `daemon.elf` and `shellui.elf` automatically.
3. Open **`http://<PS4-IP>:9080/`** in any browser for WebUI Studio, Remote PKG Installer (native BGFT), Remote Music, Adaptive Fan Control, and Services.

### Optional Payload Servers (`/data/MaxHEN/services/`)

Place any optional `ps5-payload-dev` / `ps4-payload-dev` server ELFs (`ftpsrv.elf`, `binldr.elf`, `shsrv.elf`, `gdbsrv.elf`, `rpcsrv.elf`) in `/data/MaxHEN/services/` (or `/data/MaxHEN/payloads/`), then toggle them live from **MaxHEN Toolbox → Network → Services & Servers** or **WebUI Studio `:9080`**.

### External Plugins (PS5)

### FTP server

FTP is provided by the separate
[`maxHEN-ftpsrv-plugin`](https://github.com/OnionBuddies/maxHEN-ftpsrv-plugin).
Install it as `/data/MaxHEN/plugins/FTPS00001.elf`; MaxHEN discovers and
starts the plugin, and its dynamic settings page provides enable, port, and
restart controls. The plugin retains upstream `ftpsrv` commands such as
`KILL`, `SELF`, `SCHK`, `MTRW`, and `AUTHID` where supported.

### ShadowMount+

ShadowMount+ is provided by the optional external
[`maxHEN-shadowmountplus-plugin`](https://github.com/OnionBuddies/maxHEN-shadowmountplus-plugin).
Install its descriptor-bearing ELF under `/data/MaxHEN/plugins/`; the daemon
then owns discovery, start, stop, replacement, and removal. Its dynamic
page provides an immediate scan action. The plugin requires your own `kstuff` and keeps
its own options under `/data/shadowmount/config.ini`.

### DPI (network package installer)

DPI v2 is provided by the optional external
[`maxHEN-dpiv2-plugin`](https://github.com/OnionBuddies/maxHEN-dpiv2-plugin).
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
- **LightningMods** ([etaHEN](https://github.com/etaHEN/etaHEN)) — original etaHEN foundation
- **SiSTRo** ([GoldHEN](https://github.com/GoldHEN/GoldHEN) / [OpenGoldHEN](https://github.com/EzioRamesha/opengoldhen)) — PS4 HEN architecture & firmware offset references
- **Scene Researchers & Developers:** John Tornblom, EchoStretch, Specter, Sleirsgoevy, earthonion, OSM (Master Odin), Flatz, qwertyoruiopz, fail0verflow, Kiwidog, ChendoChap, Drakmor, Buzzer-re, Znullptr, Al-Azif, BestPig, Sonic-Iso, zecoxao, SocraticBliss, Biorn1950, idc, Joonie, Vortex, red_prig, Kernel Panic, TheMagicalBlob, Niels Lohmann, Lee Thomason, kokke, Lasse Collin, Igor Pavlov, Tsuda Kageyu, Michael Maltsev, Andrey Unis, Vyacheslav Patkov, illusionyy, Bucanero, and all community testers.

### Open-Source References
`nexHEN` · `etaHEN (+ forks)` · `OpenGoldHEN / GoldHEN` · `PS4-HEN` · `Orbis Toolbox` · `kstuff` · `NineS` · `OpenOrbis` · `PS4/PS5 Payload SDK` · `elfldr` · `StubMaker` · `MinHook` · `cJSON` · `TinyXML-2` · `psdevwiki.com`

<br>

# Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

<br>

# License

This project is licensed under the [GNU General Public License v3.0](LICENSE).
Third-party components retain their respective licenses and notices.

> MaxHEN is an unofficial homebrew project and is not affiliated with Sony Interactive Entertainment.
> Use it only on hardware you own and at your own risk. No warranty is provided.
