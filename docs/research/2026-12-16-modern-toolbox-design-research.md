# MaxHEN On-Console Toolbox: Modern Visual Design & Architecture Research

**Date:** 2026-12-16  
**Baseline Audited:** `third_party/MaxHEN` at `v1.0.150`  
**Scope:** `SceShellUI` Toolbox (`CoreUI3` Settings, `PUI.UI2`/`UI3` native widgets, and `NPXS40002` RNPS HomeUI)

---

## 1. Executive Summary

Every major PS5/PS4 HEN (`etaHEN`, `GoldHEN`, `nexHEN`, `Kylin`) ships an on-console Toolbox that looks virtually identical: a flat, single-column Sony Debug Settings XML list with generic text rows and zero live hardware feedback.

Inspecting MaxHEN `v1.0.150`'s `SceShellUI` codebase shows that MaxHEN **already owns all three rendering primitives** needed to break completely out of the stock Settings mold:

1. **PUI `UI3` Custom Widget Injection (`<user_custom>` + `UserCustomElementUI.Reset`)** — already proven in `toolbox_hero_ui.cpp` and `music_focus_ui.cpp` (with GC-pinned live updates and `UI3.ProgressBar` in `plugin_progress.cpp`).
2. **PUI `UI2` Full-Canvas Overlay + Controller Capture (`Game` `ContainerScene` + `GamePad.GetData`)** — already proven in `shellui_overlay_widgets.cpp`, `prx_overlay.cpp` (compiled Mono setter thunks via `mono_compile_method`), and `hook_boot.cpp` (controller input suppression).
3. **RNPS React Native Runtime Injection in `NPXS40002` HomeUI (`JSJavaScriptExecutor.RunScript` + `ConsoleLog`)** — already proven in `home_folders_scripts.cpp` (`kCoreJs`, `NX.react()`, `NX.elements()`, bidirectional JS ↔ C++ bridge).

**Recommended Strategy:** Adopt a **hybrid 3-phase architecture** anchored by a cohesive **"Obsidian Glass & Solar Amber"** visual identity (dark obsidian glass surfaces, warm brushed-gold default accent with user-selectable hardware accents, unified obsidian-duotone SVG icons, live telemetry gauges, and strict main-thread safety):

- **Phase 1 (Tier 1 — Immediate):** Upgrade the Settings Toolbox into an **Elevated Hero + Live Telemetry Dashboard** with GC-pinned 1 Hz updates, `UI3.ProgressBar` thermal/memory gauges, a unified duotone SVG icon set, and scannable status badges.
- **Phase 2 (Tier 2 — Flagship In-Game UX):** Replace the XML-based Quick Menu (`L1 + R1 + Options`) with a **Native PUI Side Drawer** (SteamOS / PS5 Control Center–style glassmorphic cards, L1/R1 tabs, live gauges, 1-click toggles usable *in-game* without leaving gameplay).
- **Phase 3 (Tier 3 — HomeUI Differentiator):** Add an opt-in **RNPS Native HomeUI MaxHEN Hub Modal** via `home_folders_scripts.cpp` (`NX.react()`) with automatic fallback to Tier 1 on unprofiled firmwares.

---

## 2. Why Every Other HEN Toolbox Looks Identical (vs. What `SceShellUI` Actually Allows)

### 2.1 The Stock Settings XML Ceiling (`Sce.Vsh.ShellUI.Settings.CoreUI3`)

MaxHEN's Settings XML builder (`source/shellui/include/ps5_settings_ui.hpp:54-72`, `source/shellui/src/ps5_settings_ui.cpp:25-51`) exposes the complete vocabulary of Sony's Legacy Settings XML schema (`system_settings` / `debug_settings_plugin`):

| XML Tag (`ps5ui::Node::Kind`) | Visual Capability | Hard Limitation |
|---|---|---|
| `setting_list`, `link`, `button`, `toggle_switch`, `list`, `text_field`, `label` | Single-column vertical rows with `title`, `second_title`, `description`, `icon`, and 3 styles (`None`, `Center`, `Left`). | Fixed row geometry; no multi-column grids, no cards, no borders/backgrounds, no custom fonts or text colors, no progress gauges, no inline pills/badges. |
| `icon` attribute (`ps5_settings_ui.cpp:97-104`) | Renders a single PNG per row (requires `//` path escaping). | Fixed square thumbnail slot; Sony applies stock list highlight over the row. |
| `option` / `option_item` | Options-button context menu. | Text-only flyout list. |
| `user_custom` (`ps5_settings_ui.hpp:141-142`) | **Escape hatch:** allocates a `UI3.ListPanelItem` whose child `Widget` tree is populated by C++ during `UserCustomElementUI.Reset`. | Unused by other HENs for dashboards; MaxHEN already hooks it in `hook_usercustom_reset.cpp:54-86`. |

Furthermore, dynamic Settings pages only update live via `LegacyPageView` reconciliation (`source/shellui/src/settings_page_refresh.cpp:101-120`, `settings_page_update.cpp:8-21`), which only supports flat lists of `Link`, `Toggle`, `Label`, and `Button` without nested groups or custom visuals. Because `etaHEN`, `GoldHEN`, `nexHEN`, and `Kylin` stay strictly inside `setting_list` / `toggle_switch` / `link` XML, they all inherit the exact same monochrome Sony Settings chrome.

### 2.2 Proven Rendering Capabilities Already Inside MaxHEN's `SceShellUI`

MaxHEN's own codebase proves four capabilities that bypass Settings XML completely:

1. **Arbitrary `Sce.PlayStation.PUI.UI3` Widget Trees Inside Settings Pages**
   - `source/shellui/src/hook_usercustom_reset.cpp:54-86` hooks `UserCustomElementUI.Reset(Widget)` and dispatches by `g_ui.active_page` and `Element.Id`.
   - `source/shellui/src/toolbox_hero_ui.cpp:124-189, 272-384` constructs `UI3.Panel` (arbitrary `X/Y/Width/Height/BackgroundColor` with alpha), `UI3.Label` (`Text`, `TextColor`), and `UI3.ImageBox` (`ImageScaleType`, `LoadAsync(string)` GPU texture upload) on a `1300 × 188` canvas.
   - `source/shellui/src/music_focus_ui.cpp:29-56, 328-445` proves **live-updating `UI3` panels** by pinning `Label` and `ImageBox` references with `mono_gchandle_new(obj, /*pinned=*/1)` and mutating `Text` / calling `LoadAsync` dynamically without rebuilding the Settings page.
   - `source/shellui/src/plugin_progress.cpp:292-362` and `source/shellui/src/prx_overlay.cpp:653-659` prove **`UI3.ProgressBar`** (`Progress`, `Status`, `Type = Animated(1)`, `OuterBarColor`, `InnerBarColor`, `Widget.LayoutIfNeeded`) — ideal for live thermal, fan, RAM/VRAM, and storage fill bars.

2. **Full-Screen `Sce.PlayStation.PUI.UI2` Overlay Canvas + Zero-Lookup 60fps Updates**
   - `source/shellui/src/prx.cpp:458-492` resolves `LayerManager.FindContainerSceneByPath("Game")`, giving direct access to the global `1920 × 1080` virtual `RootWidget` (`shellui_overlay_widgets.cpp:25-58, 243-249`) that renders above **both** HomeUI and running games.
   - `source/shellui/src/mono_runtime.cpp:50-119` exposes `CreateUIColor(r,g,b,a)`, `CreateUIFont(size, style, weight)` (bold/black weights, arbitrary point sizes), and `CreateLabel` with `EnableThemedTextShadow = true` and `HorizontalAlignment`/`VerticalAlignment`.
   - `source/shellui/src/shellui_overlay_widgets.cpp:91-176, 349-360` exposes `UI2.Panel` (`BackgroundColor`, `BackgroundVisibility`, `BackgroundOpacity`, `BackgroundStyle`) and **compiled Mono property setter thunks** via `mono_compile_method()` (`CachedUi2Thunks`), enabling allocation-free 60fps layout/animation updates on `OnRender_Hook`.
   - `source/shellui/src/settings_ui.cpp:36-64` already queries `UISystem.LayoutSettings.SafeAreaScale` so custom full-screen/drawer UIs automatically respect TV overscan.

3. **Full Controller Interception & Input Suppression**
   - `source/shellui/src/hook_boot.cpp:226-246` hooks `Sce.PlayStation.Core.Input.GamePad.GetData` and demonstrates cleanly consuming/zeroing `Buttons`, `ButtonsDown`, `ButtonsUp`, and `AnalogLeft/Right` while keeping underlying hardware input buffers coherent. This is everything needed to drive a custom PUI drawer or full-screen hub without leaking button presses to the game or HomeUI behind it.

4. **Native React Native (RNPS) Component Injection in `NPXS40002` HomeUI**
   - `source/shellui/src/home_folders_scripts.cpp:30-676, 5005-5049` hooks `JSJavaScriptExecutor.RunScript` and `ConsoleLog` (bidirectional JS ↔ C++ RPC via `[MaxHEN]` log tags).
   - `kCoreJs` (`home_folders_scripts.cpp:133-676`) captures `require` (Webpack/Hermes and Haul), locates `React` (`createElement`, `useState`, `memo`) via `NX.react()`, inspects `base_dll` exports, and wraps `jsx`/`jsxs` via `NX.elements()`.
   - `kHomeJs` (`home_folders_scripts.cpp:720-733`) already renders React Native Flexbox views with `backgroundColor: "rgba(16, 16, 16, 0.8)"`, `borderRadius: 6`, `paddingHorizontal`, `position: "absolute"`, and `alignItems: "center"` directly on the PS5 Home screen.
   - `source/shellui/src/max_icon_source_hook.cpp:45-105` mirrors MaxHEN's custom icon into `ReactButtonShadowNode.SetinvertedIconSource` so focused RNPS buttons never blank out.

### 2.3 Main-Thread Safety Gaps Found in Existing UI Code

Before scaling up the UI, two existing main-thread I/O violations must be fixed (aligning with `docs/research/2026-12-16-kernel-panic-crash-corruption-hardening.md`):

- **`toolbox_hero_ui.cpp:208-256, 288, 357`:** Calls `fopen()` on `hero_theme.cfg`, `access()` on `hero_bg.png`/`webui_qr.png`, `max_net_get_ip_address()`, and `sceKernelGetCpuTemperature()` synchronously on the UI thread during `UserCustomElementUI.Reset`.
- **`music_focus_ui.cpp:269-314, 410-445`:** `poll_live_update()` is invoked from `OnRender_Hook` (`prx_overlay.cpp:596`) every 60 frames and synchronously calls `fopen("/user/data/MaxHEN/now_playing.txt")`, `access()`, and `stat()` on the UI main thread.
- **`toolbox_xml.cpp:792-808, 856-858`:** Calls `statvfs()` on `/data`, `/user`, and `/mnt/usb0` synchronously when building Toolbox XML; a slow/stalling USB drive can freeze ShellUI.

**Mandatory Rule for All 3 Tiers:** All filesystem reads, `statvfs`, `sysctl`, temperature/fan/power syscalls, and daemon IPC **must** run on a dedicated background telemetry thread that publishes an atomic/mutex-guarded POD snapshot (`ToolboxTelemetrySnapshot`). `OnRender_Hook` and `UserCustomElementUI.Reset` only read the in-memory snapshot.

---

## 3. Three Architectural Tiers for a Standout MaxHEN Toolbox

| Dimension | Tier 1: Elevated Settings + PUI `UI3` Dashboard | Tier 2: Native PUI `UI2` Quick-Access Drawer / Hub | Tier 3: RNPS Native HomeUI Hub (`NPXS40002`) |
|---|---|---|---|
| **Rendering Stack** | Legacy Settings XML + multiple `<user_custom>` `UI3` panels + custom duotone icons | `UI2.Panel`/`Label`/`ImageBox` on `Game` `ContainerScene` `RootWidget` + `GetData_hook` | React Native (`NX.react()`, Flexbox, `borderRadius`, native focus rings) inside `NPXS40002` |
| **Works In-Game?** | No (opens Settings app) | **Yes** — overlays live gameplay without suspending | No (HomeUI `NPXS40002` only) |
| **Firmware Stability (2.x–13.x+)** | **Very High** (`CoreUI3` + `UI3` stable across 2.30–13.60) | **Very High** (`UI2` + `Game` scene + `GamePad.GetData` stable across 2.30–13.60) | **Medium-Low** (depends on `NPXS40002` Haul/Webpack module IDs & OTA bundle drift; see `docs/homeui-settings-compat.md`) |
| **Visual Freedom** | Medium-High (rich Hero/Telemetry/Status cards above clean badged Settings list) | **High** (grid cards, radial/bar gauges, L1/R1 tabs, smooth 60fps slide/fade drawer) | **Maximum** (true PS5 glassmorphism, rounded corners, spring animations, native cover-art carousels) |
| **Engineering Cost** | Low (1–2 weeks) | Medium (2–3 weeks) | High (3–5 weeks + per-FW maintenance) |
| **Failure / Crash Risk** | Minimal | Low (isolated widget tree + clean teardown) | Medium (JS executor exceptions or remount races on game exit) |

### Tier 1 — Elevated Native Settings + PUI `UI3` Hero & Telemetry Dashboard

**Architecture:** Keep Sony's rock-solid Settings navigation, i18n (`toolbox_i18n`), confirm dialogs, and back-stack, but transform the visual experience using MaxHEN's proven `<user_custom>` hook (`hook_usercustom_reset.cpp:83-85`) and a redesigned asset/information architecture:

1. **Upgraded Live Hero + Telemetry Card (`toolbox_hero_ui.cpp`):**
   - Pin all dynamic `UI3.Label` and `UI3.ProgressBar` objects via `mono_gchandle_new(..., 1)` (matching `music_focus_ui.cpp:54-56`) and update them every 1s from the background `ToolboxTelemetrySnapshot` while `g_ui.active_page == toolbox::Page::DebugSettings` (detached cleanly on `SettingListCleanup_Hook` / `SettingPageStackOnPopping_Hook`).
   - Expand the `1300 × 188` banner to a structured **2-zone `1300 × 236` Obsidian Glass Command Deck**:
     - **Top Row:** MaxHEN Emblem + `MaxHEN` wordmark + version pill (`v1.0.150`) + firmware (`FW 10.01`) + active game badge (`Playing: PPSA01234` or `Home Screen`) + scannable WebUI QR (`116 × 116`) on the right.
     - **Bottom Telemetry Strip (4 mini glass tiles separated by 1px vertical hairlines):**
       - **Thermal Tile:** `CPU 58°C · SoC 62°C · SSD 44°C` + slim `UI3.ProgressBar` (`InnerBarColor` shifts Emerald → Amber → Crimson at 70°C / 82°C).
       - **Cooling & Power Tile:** `FAN 38% · 142W` (using `sceKernelGetCurrentFanDuty` + `sceKernelGetSocPowerConsumption` already proven in `prx_overlay.cpp:441-462`).
       - **Memory & Health Tile:** `RAM 6.2G · VRAM 4.1G · PT OK` (live `get_page_table_stats` from `prx_overlay.cpp:139-172`).
       - **Services Pill Strip:** Live colored status indicators `FTP • KLOG • BIN • WEB :9080` + console IP.
   - Use `CreateUIFont` (`UI3` font equivalent or `UI3.Label` `Font` property) to establish crisp typographic contrast instead of uniform default-size labels.
2. **Menu Hygiene & Scannable Status Badges (`toolbox_xml.cpp`):**
   - Remove the duplicate Services group (currently defined twice: `id_services_group` at `toolbox_xml.cpp:927-950` inside Network AND `id_group_services_top` at `toolbox_xml.cpp:1309-1331` at root).
   - Inject compact live status tokens into root group `second_title` strings at page-open time from the cached snapshot: e.g., Services → `2/6 active · FTP :2121, WEB :9080`, Display → `Overlay ON · 60 FPS · Top-Left`, System → `Fan Auto 68°C · Rest 5s`, Storage → `/user 214 GB free · USB0 Ready`.
   - Expose **Appearance & Theme** directly in Toolbox Preferences (`Accent`, `Glass Opacity`, `Custom Banner`) so users don't have to hand-edit `/user/data/MaxHEN/hero_theme.cfg` (and write `hero_theme.cfg` via `write_file_atomic()`).
3. **Unified Obsidian-Duotone SVG Icon System (`source/bootstrapper/assets/icons/`):**
   - Replace the 28 rainbow-gradient SVGs (e.g., `#FF7A18→#AF002D` in `icon_xml_package.svg`, `#00C6FF→#0072FF` in `icon_xml_game.svg`) with a cohesive **Obsidian-Glass Duotone** set (detailed in Section 4).

**Pros:** Zero firmware-offset maintenance; works identically across PS5 2.30–13.60+ and PS4; ships fast with minimal regression risk.  
**Cons:** Still lives inside the Settings app (cannot be used over live gameplay without leaving the game) and rows below the Hero Card remain single-column.

---

### Tier 2 — Dedicated Native PUI Full-Screen Hub / Quick-Menu Drawer

**Architecture:** Replace the current XML-based `generate_quick_menu_xml()` (`toolbox_xml.cpp:1377-1404`, triggered by holding `L1 + R1 + Options` in `hook_boot.cpp:266-270`) with a **native `UI2` right-docked Glassmorphic Quick-Access Drawer** (`560 × 980` anchored to the right safe-area edge, or expandable to a `1680 × 920` full-screen Command Hub) attached to `Game` `ContainerScene` `RootWidget`.

**Technical Mechanics (100% grounded in existing MaxHEN hooks):**
- **Rendering:** `UI2.Panel` backdrop scrim (`rgba(4, 6, 10, 0.55)`) + right-docked Obsidian Glass drawer (`rgba(10, 13, 18, 0.92)`) with a 2px Solar Amber accent rail and hairline borders. All widgets GC-pinned in a `QuickDrawerCache` and animated at 60fps via `CachedUi2Thunks` (`mono_compile_method` setters for `X`, `Width`, `Opacity`, `Text`).
- **Input Capture:** When `drawer_open == true`, `GetData_hook` (`hook_boot.cpp:226`) forwards raw `GamePadData` into a lightweight C++ `QuickDrawerInput` queue (D-pad / Left-Stick navigation, `L1`/`R1` tab switching, `Cross` toggle/invoke, `Circle` close, `Triangle` expand to Full Hub) and zeroes the returned `GamePadData` so the underlying game or HomeUI receives no stray presses.
- **4 Focused `L1`/`R1` Tabs:**
  1. **`LIVE` (Default):** 2×2 Live Telemetry Cards (CPU/SoC/SSD temps + bar, FPS + 120Hz badge, Fan Duty + Watts + manual slider step, RAM/VRAM bar) + 2×2 Quick-Action Tiles (`Overlay ON/OFF`, `Fan Curve`, `Force 120Hz`, `Mute BGM`).
  2. **`GAME`:** Running title header (`TID` + version) + instant toggle list of active Cheats & XML Patches (fetched asynchronously via `IPC_Client` on a worker thread, never blocking `OnRender_Hook`).
  3. **`SERVERS`:** 2×3 Service Status Grid (`FTP :2121`, `Klog :3232`, `BIN :9090`, `SSH :2323`, `GDB :2159`, `RPC :733`) with live green/slate indicator dots + console IP & WebUI `:9080`.
  4. **`TOOLS`:** One-tap launchers for `Music Focus`, `File Browser`, `PKG Installer`, `Full Toolbox Settings`, and `Kill Running App`.
- **Safety:** Respects `safe_area_ratio()` (`settings_ui.cpp:36-64`), auto-hides when `g_vr_active_flag` is true (`prx_overlay.cpp:597-606`), and tears down cleanly on `shellui_overlay_teardown()`.

**Pros:** **True killer differentiator** — no other PS5 HEN has a SteamOS / ROG Armoury Crate–style in-game Quick-Access Drawer with live hardware gauges and 1-click cheat/service toggles. Firmware-independent across 2.x–13.x.  
**Cons:** `UI2.Panel` does not natively support arbitrary CSS `border-radius` (rounded corners require 9-slice/pre-rendered PNG corner frames via `ImageBox`, or crisp architectural 0px–2px chamfered glass panels which actually fit a precision hardware aesthetic very well); requires maintaining a clean C++ focus/navigation state machine.

---

### Tier 3 — RNPS (React Native) Native HomeUI Tab / Modal Dashboard (`NPXS40002`)

**Architecture:** Leverage MaxHEN's existing `JSJavaScriptExecutor` hook (`home_folders_scripts.cpp:5005-5049`) and `kCoreJs` runtime (`NX.react()`, `NX.elements()`) to render a **native React Native MaxHEN Hub** directly inside `NPXS40002` HomeUI when the user presses the top-nav MaxHEN icon (instead of immediately detouring into Legacy Settings).

**Technical Mechanics:**
- **Rendering:** True React Native `View`, `Text`, `Image`, and PS5 focusable button primitives resolved from `base_dll` / `NX.react()` (`home_folders_scripts.cpp:509-565`). Supports native Flexbox grids, true `borderRadius`, layered `rgba()` glass cards, PS5's native focus ring/elevation, smooth transitions, and high-res game cover art from the HomeUI tile cache.
- **Data Bridge:** Two options:
  1. **Zero-network C++ Bridge (Recommended):** Reuse the proven `console.log("[MaxHEN] hub ...")` → `console_log_detour` → `run_script(executor, ...)` RPC channel (`home_folders_scripts.cpp:4871-4992`) to push `ToolboxTelemetrySnapshot` JSON at 1 Hz and dispatch toggle/service commands back to the daemon.
  2. **Loopback `:9080` API:** Where RNPS's `fetch`/`XMLHttpRequest` permits `http://127.0.0.1:9080/api/...`, reuse the exact same REST endpoints already built for MaxHEN Studio WebUI.
- **Graceful Fallback:** If `NX.access().kind` is `null` or a future firmware/OTA `NPXS40002` bundle changes internal view/focus exports, the top-nav button (`MaxHEN?NavUI=1` from `homeui_top_nav_patch.cpp`) seamlessly falls back to opening the Tier 1 Settings Toolbox.

**Pros:** Looks 100% first-party Sony PS5 — true rounded glass cards, native PS5 focus sound & glow, instant HomeUI responsiveness, live game cover art for Cheats/Patches/Saves.  
**Cons / Risks:** Highest maintenance surface — `docs/homeui-settings-compat.md` documents 20+ distinct `NPXS40002` bundles (legacy pre-Hermes, plain-JS 8.x, Hermes 9.x–13.x, plus separate `/mnt/rnps` OTA bundles like `4.03 OTA`, `5.50 OTA`, `13.600.007 OTA`). Only runs on HomeUI (not in-game). Must be strictly **opt-in / fallback-safe** so an unprofiled OTA bundle never breaks Toolbox access.

---

## 4. Visual Design Direction: "Obsidian Atelier" (More PS5 than PS5)

### 4.1 Why Current Visuals Feel Fragmented

Right now, MaxHEN's UI mixes three clashing visual languages:
- `toolbox_hero_ui.cpp` uses dark blue-slate (`#0F1726`) with electric cyan (`#24D1F5`) and a gold bottom hairline.
- `source/bootstrapper/assets/icons/icon_xml_*.svg` uses 2015-era glossy iOS/Android rainbow gradients (`#FF7A18 → #AF002D`, `#00C6FF → #0072FF`) with heavy white top-shine overlays.
- `shellui_overlay_widgets.cpp` uses neon RGB per-metric labels (`#66FF66` green, `#B366FF` purple, `#FFE600` yellow) on 70% pure black.

### 4.2 The "Obsidian Atelier" Design System

To feel **unmistakably MaxHEN** — more refined than stock Sony Settings, zero generic AI purple, zero flat grey lists — adopt an **editorial dark obsidian glass + warm brushed gold** hardware-instrument aesthetic (inspired by PS5 30th Anniversary hardware, precision audio gear, and SteamOS OLED):

#### Color & Surface Tokens

| Token | Hex / RGBA | Role |
|---|---|---|
| `surface.obsidian` | `#0A0D12` @ `90%` (`0.04, 0.05, 0.07, 0.90`) | Primary Hero Card & Quick-Drawer glass backdrop |
| `surface.card` | `#121722` @ `88%` (`0.07, 0.09, 0.13, 0.88`) | Nested telemetry & quick-action tiles |
| `surface.card.focus` | `#1B2333` @ `96%` (`0.11, 0.14, 0.20, 0.96`) | Focused tile background |
| `border.specular` | `#FFFFFF` @ `14%` (`1.00, 1.00, 1.00, 0.14`) | 1px top glass rim & subtle tile dividers |
| `accent.primary` *(Default: Solar Amber)* | `#F5B74F` (`0.96, 0.72, 0.31, 1.00`) | Signature MaxHEN accent rail, active tab, focus bar, primary badges |
| `accent.soft` | `#FFD584` (`1.00, 0.84, 0.52, 0.95`) | Secondary telemetry highlight & version pill |
| `text.primary` | `#F8FAFC` (`0.97, 0.98, 0.99, 1.00`) | Titles, active metric values |
| `text.secondary` | `#94A3B8` (`0.58, 0.64, 0.72, 0.92`) | Subtitles, shortcut hints, inactive labels |
| `status.ok` | `#34D399` (`0.20, 0.83, 0.60, 1.00`) | Service running, nominal temps (`<70°C`), PT healthy |
| `status.warn` | `#F5B74F` (`0.96, 0.72, 0.31, 1.00`) | Warm temps (`70–81°C`), high RAM/VRAM (`>80%`) |
| `status.hot` | `#F43F5E` (`0.96, 0.25, 0.37, 1.00`) | Hot temps (`≥82°C`), error state, PT pressure |

**Curated User-Selectable Accents (in `hero_theme.cfg`):**
1. **`amber` (Default — "Obsidian Gold"):** `#F5B74F` / `#FFD584` — signature MaxHEN identity.
2. **`cyan` ("Ice Telemetry"):** `#22D3EE` / `#67E8F9`
3. **`ps5` ("Cobalt Pro"):** `#0A84FF` / `#64D2FF`
4. **`emerald` ("Matrix Pulse"):** `#34D399` / `#6EE7B7`
5. **`crimson` ("Redline"):** `#FB7185` / `#FDA4AF`

#### Typography Hierarchy (10-Foot TV Legibility)

Using `CreateUIFont(size, style, weight)` (`mono_runtime.cpp:68`) with `EnableThemedTextShadow = true`:
- **Display / Card Title:** `28pt`, Bold (`style=1, weight=900`), `#F8FAFC` — `"MaxHEN"` + `"v1.0.150"` in `accent.soft`.
- **Primary Telemetry Readout:** `22pt`, Bold (`style=1, weight=700`), `#F8FAFC` or semantic thermal color — `"62°C"`, `"60 FPS"`, `"142W"`.
- **Section / Tile Label:** `16pt`, Bold (`style=1, weight=700`), uppercase tracked (`"THERMALS"`, `"SERVICES"`, `"MEMORY"`), `#94A3B8`.
- **Hint / Footer:** `15pt`, Regular (`style=0, weight=500`), `#94A3B8` @ `85%`.

#### Unified Obsidian-Duotone Icon Language

Replace the 28 rainbow-gradient SVGs in `source/bootstrapper/assets/icons/icon_xml_*.svg` (built automatically by `source/bootstrapper/CMakeLists.txt:42`) with a single cohesive template:
- **Container:** `56 × 56` squircle (`rx="14"`) filled with vertical dark obsidian gradient (`#1B2230 → #0D1118`), `1px` top-lit specular border (`#FFFFFF` at `18%` top fading to `4%` bottom), and a subtle radial inner glow at the bottom-right tinted by category family (Amber for Core/System, Cyan for Network/Display, Emerald for Game/Media).
- **Glyph:** Crisp `2px` geometric `#F8FAFC` vector icon with **one** accent-colored focal dot/path (duotone).
- **Result:** Every row in Settings, every tile in the Tier 2 Drawer, and every nav item in WebUI Studio shares one unmistakable, high-craft visual language.

#### Status Pills & Motion
- **Structured Text Pills (Tier 1 XML):** Standardize `second_title` formatting to `[STATE]  ·  metric  ·  context`, e.g.:
  - `[2/6 ON]  ·  FTP :2121 · WebUI :9080`
  - `[AUTO 68°C]  ·  Fan 38% · CPU 58°C`
  - `[ACTIVE]  ·  60 FPS · Top-Left · Compact`
- **Motion & Focus (Tier 2 & Tier 3):** 140ms cubic-out slide-in from right edge (`X: 1920 → 1340`) with synchronized scrim fade (`0 → 0.55`). Focused tiles show a crisp `3px` `accent.primary` left rail + `surface.card.focus` fill — zero slow fades or bouncy animations that feel sluggish on a DualSense D-pad.

---

## 5. Prioritized Implementation Roadmap

### Prerequisite: Shared Background Telemetry Snapshot (All Phases)
- **New module:** `source/shellui/include/toolbox_telemetry.hpp` + `source/shellui/src/toolbox_telemetry.cpp`.
- **What it does:** Runs a single detached background thread (1 Hz when Toolbox or Quick Drawer is visible; 0.2 Hz or paused when closed) that gathers:
  - CPU/SoC/SSD temps, fan duty, SoC Watts, RAM/VRAM + page-table health, FPS, IP address, running game `TID`, active service states, `/data`/`/user`/`/mnt/usb0` `statvfs` (cached every 10s), `hero_theme.cfg` palette, and `now_playing.txt` metadata.
- **Safety:** Fixes the existing UI-thread blocking I/O in `toolbox_hero_ui.cpp`, `music_focus_ui.cpp`, and `toolbox_xml.cpp`. Zero blocking syscalls or file I/O ever touch `OnRender_Hook` or `UserCustomElementUI.Reset`.

### Phase 1 — Elevated Settings Dashboard & Visual Overhaul (Tier 1)
1. **Refactor `source/shellui/src/toolbox_hero_ui.cpp`:**
   - Upgrade to the `1300 × 236` **Obsidian Atelier Command Deck** (default `amber` accent) with 4 live telemetry sub-tiles, `UI3.ProgressBar` thermal/RAM gauges (reusing `plugin_progress.cpp:292-362` color patterns), service status dots, and QR code.
   - Pin dynamic `UI3.Label`/`ProgressBar` handles via `mono_gchandle_new(..., 1)` and add `toolbox_hero::poll_live_update()` (called at 1 Hz from `OnRender_Hook` only while `g_ui.active_page == toolbox::Page::DebugSettings`) + `toolbox_hero::detach_panel()` on page cleanup/pop.
2. **Unify `source/bootstrapper/assets/icons/icon_xml_*.svg`:**
   - Regenerate all 28 SVGs using the Obsidian-Glass Duotone template; rebuild PNGs automatically via `source/bootstrapper/CMakeLists.txt`.
3. **Clean up & badge `source/shellui/src/toolbox_xml.cpp`:**
   - Remove the duplicate `Services & Servers` group (`id_services_group` vs `id_group_services_top`).
   - Populate root group `second_title` badges from `ToolboxTelemetrySnapshot`.
   - Add an **Appearance & Theme** submenu under Preferences (`Accent`, `Card Opacity`, `Reset Banner`) writing `hero_theme.cfg` via `write_file_atomic()`.

### Phase 2 — Native PUI `UI2` Quick-Access Side Drawer (Tier 2)
1. **New module:** `source/shellui/src/quick_drawer_ui.cpp` + `quick_drawer_input.cpp`.
2. **Wire to `L1 + R1 + Options` (`source/shellui/src/hook_boot.cpp:266-310`):**
   - Instead of navigating to `generate_quick_menu_xml()`, toggle the native `UI2` Obsidian Glass Side Drawer right over the running game or HomeUI.
   - Capture D-pad / L1 / R1 / Cross / Circle in `GetData_hook` with clean passthrough suppression while open.
3. **Implement 4 `L1`/`R1` tabs (`LIVE`, `GAME`, `SERVERS`, `TOOLS`):**
   - Drive 60fps slide/fade animation and 1 Hz telemetry updates via compiled `UI2` setter thunks (`mono_compile_method`, matching `shellui_overlay_widgets.cpp:91-176`).
   - Dispatch toggle/cheat/service actions asynchronously to `IPC_Client` on a worker thread so `OnRender_Hook` stays lock-free and stutter-free.

### Phase 3 — Opt-In RNPS HomeUI MaxHEN Hub Modal (Tier 3)
1. **Extend `source/shellui/src/home_folders_scripts.cpp`:**
   - Add `kHubJs` alongside `kHomeJs`, using `kCoreJs`'s `NX.react()` and `NX.elements()` to mount a native React Native PS5-glassmorphic **MaxHEN Hub** modal in `NPXS40002`.
   - Bridge live telemetry and commands over the existing `[MaxHEN]` `ConsoleLog` ↔ `RunScript` channel (`home_folders_scripts.cpp:4952-4992`).
2. **Top-Nav Integration + Automatic Fallback:**
   - Route the HomeUI top-nav MaxHEN icon to open the RNPS Hub when `hub_ready == true`, with instant zero-crash fallback to Tier 1 Settings Toolbox on any unprofiled or OTA firmware bundle.

---

## 6. Primary Source Citations

- `source/shellui/src/toolbox_hero_ui.cpp:124-384` — Existing `UI3` Hero Panel, `HeroPalette`, `ImageBox.LoadAsync`, and synchronous `fopen`/`access` calls.
- `source/shellui/src/hook_usercustom_reset.cpp:54-86` — `UserCustomElementUI.Reset` hook dispatching `<user_custom>` panels by `active_page` and `Element.Id`.
- `source/shellui/src/music_focus_ui.cpp:29-56, 328-445` — Proven GC-pinned live `UI3` panel update pattern (and UI-thread `fopen`/`stat` to migrate).
- `source/shellui/src/plugin_progress.cpp:292-362` — Proven `UI3.ProgressBar` (`Progress`, `Status`, `Type`, `OuterBarColor`, `InnerBarColor`).
- `source/shellui/include/ps5_settings_ui.hpp:54-198` & `source/shellui/src/ps5_settings_ui.cpp:25-120` — Complete Legacy Settings XML schema and `//` icon path escaping.
- `source/shellui/src/toolbox_xml.cpp:792-808, 927-950, 1291-1405` — Root Toolbox layout, duplicate Services group, synchronous `statvfs`, and current XML Quick Menu.
- `source/shellui/src/settings_page_refresh.cpp:101-120` & `settings_page_update.cpp:8-21` — `LegacyPageView` live reconciliation limits.
- `source/shellui/src/shellui_overlay_widgets.cpp:25-58, 91-176, 349-435` — `UI2.Panel`/`Label` creation and `mono_compile_method` compiled setter thunks.
- `source/shellui/src/mono_runtime.cpp:50-139` — `CreateUIColor`, `CreateUIFont`, `CreateLabel` (`EnableThemedTextShadow`), `Widget_Append_Child`.
- `source/shellui/src/prx_overlay.cpp:139-172, 350-487, 541-660` — Live telemetry syscalls (`sceKernelGetCpuTemperature`, `sceKernelGetSocSensorTemperature`, `sceKernelGetCurrentFanDuty`, `sceKernelGetSocPowerConsumption`, `get_page_table_stats`), `OnRender_Hook`, and VR hiding.
- `source/shellui/src/settings_ui.cpp:36-64` — `UISystem.LayoutSettings.SafeAreaScale` TV safe-area calculation.
- `source/shellui/src/prx.cpp:458-492, 566-682` — `LayerManager.FindContainerSceneByPath("Game")` and complete Mono hook table.
- `source/shellui/src/hook_boot.cpp:226-310` — `GamePad.GetData` hook, input suppression pattern, and `L1 + R1 + Options` Quick Menu hold detector.
- `source/shellui/src/home_folders_scripts.cpp:30-735, 4850-5049` — `JSJavaScriptExecutor.RunScript`/`ConsoleLog` bridge, `kCoreJs` (`NX.react()`, `NX.elements()`), and RNPS Flexbox styling in `NPXS40002`.
- `source/shellui/src/max_icon_source_hook.cpp:45-105` — `ReactButtonShadowNode.SetIconSource` → `SetinvertedIconSource` focus-icon mirroring.
- `source/bootstrapper/assets/icons/icon_xml_*.svg` & `source/bootstrapper/CMakeLists.txt:42` — SVG → PNG icon pipeline.
- `docs/homeui-settings-compat.md` — `NPXS40002` / `NPXS40008` bundle matrix across PS5 2.30–13.60 and OTA variants.
- `docs/research/2026-12-16-kernel-panic-crash-corruption-hardening.md` — Main-thread I/O and atomic file-write safety requirements.
