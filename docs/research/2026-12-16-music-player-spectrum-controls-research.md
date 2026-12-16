# Research Report: Remote Music Player + On-Console Toolbox Music Focus Mode

**Target Project:** MaxHEN (`/Users/rameshvenketraman/ps4mount/third_party/MaxHEN`)  
**Topic:** Animated Visual Spectrum Analyzer, Live Progress Bar (`elapsed / duration`), and On-Console Playback Controls  
**Date:** 2026-12-16  
**Status:** Architecture & Implementation Research (Primary Source Verified)

---

## Executive Summary

MaxHEN's Remote Music Player already streams **48 kHz stereo S16 PCM** from the browser (Web Studio `:9080`) through the daemon (`remote_audio.cpp`) directly into the **ShellUI process** (`shellui_audio.cpp`) over loopback TCP `127.0.0.1:9081` (`MXAU` binary protocol).

This creates an unusually clean architectural advantage:

1. **In-Process PCM Access for On-Console Spectrum:** `shellui_audio.cpp` already receives every `1024`-sample (`21.33 ms`) stereo S16 PCM frame on its own background pthread (`audio_server_worker`) inside the ShellUI address space. Computing a 20-to-24-band spectrum inside `audio_server_worker` and publishing it via a lock-free atomic snapshot gives `music_focus_ui.cpp` real-time 60 fps audio-reactive bars with **zero disk I/O, zero extra IPC, and zero `OnRender_Hook` blocking**.
2. **Existing UI-Thread Hazard to Fix First:** `music_focus::poll_live_update()` (`music_focus_ui.cpp:410-445`) is currently invoked from `OnRender_Hook` (`prx_overlay.cpp:599`) and calls `std::fopen`, `::access`, and `::stat` directly on the ShellUI render thread. Moving metadata/cover polling to a dedicated background thread (matching `toolbox_hero_ui.cpp:6-10, 130-137`) eliminates UI-thread I/O stalls while enabling live progress/status updates.
3. **Bi-Directional Remote Control:** Because the playlist (`rmQueue`) lives on the browser ("Zero Copy") and `rmPump()` already polls `GET /api/audio/status` every `120–180 ms` (`assets/web_studio/index.html:3367, 3377`), on-console **Play/Pause**, **Volume**, and **Stop** take effect immediately on the PS5 daemon, while **Next Track** and **Previous Track** cleanly ride a monotonic `remote_cmd_seq` + `remote_cmd` field on `GET /api/audio/status` (sub-180 ms latency, zero new connections).

---

## A. Current Audio Pipeline & Metadata Audit

### 1. End-to-End Audio Flow

```
Browser (Web Studio :9080, assets/web_studio/index.html)
  ├─ Mode 1 (Primary, Decoded PCM):
  │    AudioContext.decodeAudioData() [+ OfflineAudioContext 10-band EQ]
  │    → 48kHz stereo Float32 → S16 PCM chunks (up to 24,000 frames / 0.5s)
  │    → POST /api/audio/push?gen=<rmGen>  (index.html:3220-3239, 3390-3405)
  └─ Mode 2 (Hi-Res Live Fallback):
       <audio> → MediaElementSource → 10-band EQ → AnalyserNode(fftSize=64)
       → ScriptProcessorNode(4096) → GainNode(0) → S16 PCM batches every 120ms
       → POST /api/audio/push?gen=<rmGen>  (index.html:3270-3310, 3357-3366)
                        │
                        ▼
Daemon (source/daemon/source/http_routes_system.cpp & remote_audio.cpp)
  ├─ POST /api/audio/control  (start/pause/resume/stop/bgm_mute/volume) (http_routes_system.cpp:878-940)
  ├─ POST /api/audio/push     → remote_audio::push_pcm() into 960 KB (5s) ring buffer (remote_audio.cpp:57, 469-487)
  ├─ POST /api/audio/cover    → now_playing_set_cover() (http_routes_system.cpp:518-547)
  └─ audio_worker() thread    → pops 1024-sample stereo frames (4096 B, ~21.33 ms) (remote_audio.cpp:285-405)
       ├─ Preferred path: TCP 127.0.0.1:9081 ("MXAU" relay) → ShellUI (remote_audio.cpp:100-134, 309-355)
       └─ Fallback path:  Daemon-local sceAudioOutOpen / sceAudioOutOutput (remote_audio.cpp:180-271, 367-403)
                        │
                        ▼
ShellUI (source/shellui/src/shellui_audio.cpp)
  ├─ audio_server_worker() pthread listening on 127.0.0.1:9081 (shellui_audio.cpp:331-402)
  ├─ MXAU commands: kCmdPcm=1, kCmdVol=2, kCmdStop=3, kCmdBgmMute=4 (shellui_audio.cpp:55-59)
  ├─ Outputs 1024-sample 48kHz stereo S16 frames via sceAudioOutOutput (type=1 BGM / type=0 MAIN)
  └─ Hooks sceAudioOutOutput, sceAudioOutOutputs, sceAudioOutSetVolume to mute other 8-ch BGM handles (shellui_audio.cpp:133-220)
```

### 2. Where `now_playing.txt` & Cover Art Are Written and Read

- **Writer (Daemon):** `source/daemon/source/remote_pkg_http.cpp:1536-1595`
  - `write_now_playing_locked()` (`remote_pkg_http.cpp:1542-1549`) atomically writes `/data/MaxHEN/now_playing.txt` (`chmod 0666`) with exactly 4 newline-separated fields:
    1. `title`
    2. `artist`
    3. `album`
    4. `cover_path` (e.g. `/user/data/MaxHEN/now_playing_cover_0.jpg`, ping-ponging slots `0`/`1` so `ImageBox.LoadAsync` detects path changes, `remote_pkg_http.cpp:1573-1580`).
  - Triggered by `POST /api/audio/control` (`cmd == "start"` calls `now_playing_set_meta()`, `cmd == "stop"` calls `now_playing_clear()`, `http_routes_system.cpp:898-907`) and `POST /api/audio/cover` (`http_routes_system.cpp:544`).
- **Reader (ShellUI):** `source/shellui/src/music_focus_ui.cpp:269-314`
  - `read_now_playing()` opens `/user/data/MaxHEN/now_playing.txt` (fallback `/data/MaxHEN/now_playing.txt`), reads 4 lines, and checks cover existence via `::access()` + `::stat()` (`file_mtime`, `music_focus_ui.cpp:58-63`).
  - **Main-thread safety issue:** `poll_live_update()` (`music_focus_ui.cpp:410-445`) is called directly from `OnRender_Hook` (`source/shellui/src/prx_overlay.cpp:599`) every `kOverlayUpdateIntervalFrames` (~60 frames), executing synchronous `fopen`/`access`/`stat` on the ShellUI render thread.

### 3. Available vs. Missing Telemetry & Metadata

| Field | Available in Browser (`index.html`) | Available in Daemon (`remote_audio.cpp`) | Available in ShellUI (`music_focus_ui.cpp`) | Gap to Close |
| :--- | :--- | :--- | :--- | :--- |
| `title`, `artist`, `album` | Yes (`rmReadTags`) | Yes (`now_playing.txt`) | Yes (`read_now_playing`) | Move read off UI thread |
| `cover_path` | Yes (`rmSyncCover`) | Yes (`now_playing_cover_{0,1}`) | Yes (`ImageBox.LoadAsync`) | Move `stat`/`access` off UI thread |
| `playing`, `paused` | Yes (`rmPaused`) | Yes (`Status.playing/paused`) | Partial (`g_remote_playing` only) | Expose `playing`/`paused` to `music_focus_ui` |
| `played_ms` / `elapsed_ms` | Yes (`rmBaseFrame/48000 + st.played_ms/1000`) | `played_ms` only (resets on seek!) | **No** | Pass `seek_base_ms` in `cmd:"start"`, compute `elapsed_ms = seek_base_ms + played_ms` |
| `duration_ms` | Yes (`rmTotal/48000` or `rmAudEl.duration`) | **No** | **No** | Pass `duration_ms` in `cmd:"start"` and store in `remote_audio` |
| `volume` (0–100) | Yes (`#rmVol`) | Yes (`Status.volume`) | Yes (`shellui_audio::g_volume`) | Expose getter `shellui::audio::volume()` + sync back to Web Studio |
| **PCM Spectrum (16–24 bands)** | Partial (choppy 5–8 Hz raw samples in PCM mode; `fftSize=64` in Live mode) | **No** (has PCM in `audio_worker`) | **No** (has PCM in `audio_server_worker`) | Compute real-time 20-band FFT in `shellui_audio.cpp` + 60 fps `rAF` FFT in `index.html` |
| **Remote Queue Commands (`next`/`prev`)** | Local only (`rmNext`/`rmPrevBtn`) | **No** | **No** | Add `remote_cmd_seq` + `remote_cmd` to daemon `Status` and poll in `rmPump()` |

---

## B. Animated Visual Spectrum Analyzer

### 1. On-Console Spectrum (`shellui_audio.cpp` + `music_focus_ui.cpp`)

#### Audio Analysis Engine (Zero Disk I/O, Zero Lock Contention)
In `source/shellui/src/shellui_audio.cpp:370-379`, every `kCmdPcm` packet delivers `1024` stereo S16 frames (`4096` bytes) at `48 kHz` (`~46.875 packets/sec`) on the background `audio_server_worker` pthread.

1. **Downmix & Window (`256`-point Real FFT):**
   - Take 256 mono samples (`(L + R) * 0.5f / 32768.0f`, stride 4 across the 1024-sample frame, or the first 512 samples downsampled 2:1 to `24 kHz` effective rate so the 128 frequency bins span `0–12 kHz` with `93.75 Hz` bin width — ideal for musical spectrum resolution!).
   - Multiply by a precomputed 256-entry Hann window table and run an in-place iterative radix-2 Cooley-Tukey FFT (~30 lines of C++, zero heap allocation, ~20 µs on PS5 Zen 2).
2. **20 Logarithmic Frequency Bands (`kSpectrumBands = 20`):**
   - Group the 128 magnitude bins into 20 perceptually spaced bands (sub-bass ~60 Hz up to brilliance ~12 kHz), convert to dB (`20 * log10f(mag + 1e-6f)`), normalize `-54 dB .. -4 dB` → `[0.0f, 1.0f]`, and quantize to `uint8_t` (`0..255`).
   - Pack into a tiny lock-free snapshot struct in `shellui_audio.hpp`:
     ```cpp
     struct AudioTelemetrySnapshot {
       uint64_t seq = 0;           // bumped on every PCM/meta update
       uint64_t pcm_time_ms = 0;   // monotonic ms of last non-silent PCM frame
       uint32_t elapsed_ms = 0;
       uint32_t duration_ms = 0;
       uint8_t  bands[20] = {};    // 0..255 normalized spectrum energy
       uint8_t  volume = 85;
       bool     playing = false;
       bool     paused = false;
     };
     ```
   - Use a **seqlock** (`std::atomic<uint32_t> g_seq`: odd while writing, even when stable) so `audio_server_worker` never blocks and `OnRender_Hook` reads a consistent 48-byte snapshot in ~20 ns with **zero mutexes and zero syscalls**.
3. **Graceful Fallback Envelope:**
   - If the daemon is using its direct `sceAudioOutOutput` fallback (`remote_audio.cpp:391`) or PCM timestamps are stale (`> 400 ms`) while `playing && !paused`, `music_focus_ui.cpp` smoothly blends to a subtle deterministic ambient wave (`0.10 + 0.14 * sin(...)`) so the visualizer remains alive without faking loud peaks; when `paused` or stopped, bars decay smoothly to a 4 px baseline.

#### UI3 Rendering in `music_focus_ui.cpp` (Strict Main-Thread Safety)
- **Layout inside the `1300 × 560` Hero Card (`music_focus_ui.cpp:339-395`):**
  - Left column (`x = 36 .. 708`, width `672 px`):
    - `y = 24`: Status badge (`NOW PLAYING • MUSIC FOCUS (LIVE)`)
    - `y = 74`: Track Title (`Label`, height `68`)
    - `y = 148`: Artist (`Label`, height `44`)
    - `y = 196`: Album (`Label`, height `38`)
    - `y = 252 .. 364` (**112 px tall**): **20-Bar Animated Spectrum Equalizer**
      - Backing track panel (`x = 36, y = 252, w = 672, h = 112`, dark glass `rgba(0.06, 0.08, 0.14, 0.55)`)
      - 20 `UI3.Panel` bars: `bar_w = 24 px`, `gap = 8 px`, `x_i = 52 + i * 32`, `baseline_y = 356`, `max_h = 96 px`, `min_h = 4 px`.
      - Styled with `Panel.BackgroundColor` via `CreateUIColor(...)` (proven in `toolbox_hero_ui.cpp:521-532`), transitioning smoothly across the bar index (e.g. cyan → accent → magenta/gold using `toolbox_hero::accent_rgb` or a dedicated Music Focus palette).
    - `y = 384`: **Live `UI3.ProgressBar`** (`x = 36, y = 384, w = 672, h = 12`)
    - `y = 408`: Time & Status Readout (`01:42 / 03:55  •  Vol 85%  •  Playing`, `x = 36, y = 408, w = 672, h = 36`)
    - `y = 468`: Subtle footer (`HDMI 48kHz AudioOut (:9081)  •  Use controls below for Play/Pause, Track & Volume`)
  - Right column (`x = 748, y = 20, w = 520, h = 520`): Square Album Art `UI3.ImageBox` (unchanged).
- **Per-Frame Animation Hook (`music_focus::tick_on_render()`):**
  - Call `max::shellui::music_focus::tick_on_render()` from `OnRender_Hook` (`source/shellui/src/prx_overlay.cpp:596`, right beside `quick_drawer::tick_on_render`).
  - Early-return immediately if `!g_live.attached` (zero cost outside Music Focus Mode).
  - **Cache `MonoMethod *` setters once** during `attach_panel` (`Widget.Y`, `Widget.Height`, `ProgressBar.Progress`, `Widget.NeedsLayout`, `Widget.LayoutIfNeeded`) instead of calling `mono_class_from_name` + `mono_class_get_property_from_name` per frame (`music_focus_ui.cpp:85-103`).
  - Apply asymmetric exponential smoothing per bar (`bar_cur[i] += (target - bar_cur[i]) * (target > bar_cur[i] ? 0.45f : 0.14f)`).
  - **Dirty threshold:** Only invoke `Widget.Y` / `Widget.Height` setters when `std::abs(new_h - last_h[i]) >= 0.75f`. When idle/paused, 0 Mono calls per frame; when active, ≤ 40 cached setter invokes (~60–100 µs total).
  - **GC Safety:** Pin all 20 bar `MonoObject*` handles + progress bar + time label via `mono_gchandle_new(obj, 1)` and free them deterministically in `detach_panel()` (`music_focus_ui.cpp:316-326`, called from `hook_page_stack.cpp:60, 96` and `shellui_runtime.cpp:135`).

### 2. Web Studio Spectrum Visualizer (`assets/web_studio/index.html`)

#### Current Limitations
- `#rmViz` (`index.html:739`) is only `44 px` tall and is redrawn only inside `rmPump()` (`setInterval` at `120 ms` or `180 ms` = **5.5–8 fps**).
- In Decoded PCM mode (`index.html:3381-3385`), it plots 24 raw waveform samples (`Math.abs(rmPcmL[idx])`) rather than frequency spectrum.
- In Live Fallback mode (`index.html:3288`), `rmAnalyser.fftSize = 64` gives only 32 linear bins.
- `#rmSeek` (`index.html:3388, 3582`) is overwritten by `rmPump()` even while the user is dragging the slider thumb.

#### Upgrade Design
1. **60 fps `requestAnimationFrame` Loop (`rmVizLoop`):**
   - Increase `<canvas id="rmViz">` height to `76 px` (with `devicePixelRatio` scaling for sharp retina/mobile rendering).
   - Maintain `rmBarVals = new Float32Array(32)` and `rmPeakVals = new Float32Array(32)` with fast attack (`0.42`), smooth bar decay (`0.14`), and slow peak-hold cap drop (`0.012`).
   - Draw rounded gradient bars (`linearGradient` from theme cyan → indigo/accent) + bright 2 px peak-hold caps.
2. **Real Spectrum in Both Modes:**
   - **Live Fallback mode:** Increase `rmAnalyser.fftSize = 256` (`128` frequency bins), read `getByteFrequencyData` inside `rAF`, and map logarithmically to 32 bars.
   - **Decoded PCM mode:** Interpolate current playback sample (`playFrame = Math.floor((rmLastKnownSec + (performance.now() - rmLastStatusTs) / 1000) * 48000)`) and run a tiny inline 256-point radix-2 JS FFT (Hann-windowed) on `rmPcmL` inside `rAF` (takes < 0.15 ms in V8/WebKit), mapping bins logarithmically to 32 bars.
3. **Smooth Progress Scrubber (`#rmSeek`):**
   - Track `rmSeeking = false` on `pointerdown`/`mousedown`/`touchstart` and clear on `change`/`pointerup`. While `rmSeeking` is true, skip overwriting `$("rmSeek").value` in `rmPump()`, and update `$("rmTime")` live as the user drags (`oninput`).
   - Style `#rmSeek` track progress dynamically via CSS custom property `--pct` (`linear-gradient(to right, var(--accent) var(--pct), rgba(255,255,255,.14) var(--pct))`).

---

## C. Live Progress Bar (`elapsed / duration`)

### 1. Tracking & Publishing `elapsed_ms`, `duration_ms`, `playing`, `paused`

1. **Web Studio (`assets/web_studio/index.html:3261-3269, 3582-3595`):**
   - Update `rmStartControl(f, gen, durationMs, seekBaseMs)` to include `"duration_ms"` and `"seek_base_ms"` in the `POST /api/audio/control` JSON payload:
     - Decoded PCM mode: `durationMs = Math.round((rmTotal / 48000) * 1000)`, `seekBaseMs = Math.round((rmBaseFrame / 48000) * 1000)`.
     - Live Fallback mode: `durationMs = Math.round((rmAudEl.duration || 0) * 1000)`, `seekBaseMs = Math.round((rmAudEl.currentTime || 0) * 1000)`.
2. **Daemon (`remote_audio.hpp`, `remote_audio.cpp`, `http_routes_system.cpp`):**
   - Extend `remote_audio::start(uint64_t gen, const std::string &title, uint64_t duration_ms = 0, uint64_t seek_base_ms = 0)`.
   - Store `g_duration_ms` and `g_seek_base_ms` in `remote_audio.cpp`.
   - Compute `elapsed_ms = g_seek_base_ms + ((g_played_bytes * 1000ULL) / (kSampleRate * 4ULL))`, clamped to `g_duration_ms` when `g_duration_ms > 0`.
   - Expose `duration_ms` and `elapsed_ms` in `remote_audio::Status` and `GET /api/audio/status` (`http_routes_system.cpp:170-188`).
   - **Relay to ShellUI via `MXAU` (`kCmdMeta = 5`):**
     ```cpp
     #pragma pack(push, 1)
     struct RelayMetaPayload {
       uint32_t elapsed_ms;
       uint32_t duration_ms;
       uint8_t  playing;
       uint8_t  paused;
       uint8_t  volume;
       uint8_t  reserved;
     };
     #pragma pack(pop)
     ```
     Send `kCmdMeta` from `remote_audio.cpp::audio_worker()` every ~12 frames (~256 ms) and immediately on `start`/`pause`/`resume`/`stop`/`set_volume`. `shellui_audio.cpp` receives `kCmdMeta` on `audio_server_worker` and updates the same lock-free seqlock `AudioTelemetrySnapshot`.
3. **Background Poller in `music_focus_ui.cpp` (Replacing UI-Thread Disk I/O):**
   - Spawn a lightweight detached/stoppable background pthread (identical to `toolbox_hero_ui.cpp:130-137`) that wakes every `500 ms` while `g_panel_visible` is true (and sleeps `2500 ms` when hidden).
   - Reads `/user/data/MaxHEN/now_playing.txt` and `stat()`s the cover path **exclusively on the background thread**, publishing a `NowPlayingSnapshot` under a short `std::mutex` (copied by `poll_live_update()` only when `generation` increments).
   - Result: **Zero `fopen`, `stat`, or `access` calls on `OnRender_Hook`**.

### 2. Rendering `UI3.ProgressBar` + Time Readout (`music_focus_ui.cpp`)

Using the proven `UI3.ProgressBar` pattern from `toolbox_hero_ui.cpp:555-570` and `plugin_progress.cpp:292-322, 594-633`:

- Create `UI3.ProgressBar` in `attach_panel()`:
  - `X = 36`, `Y = 384`, `Width = 672`, `Height = 12`
  - `Type = 0` (Static) or `1` (Animated light sweep while playing)
  - `Status = 0` (`Default` while playing, `1` = `Paused` when paused — see `plugin_progress.cpp:309`)
  - `OuterBarColor = CreateUIColor(0.16f, 0.21f, 0.30f, 0.85f)`
  - `InnerBarColor = CreateUIColor(r, g, b, 0.96f)` (active accent color)
  - Pin handle via `mono_gchandle_new(bar, 1)`.
- Update inside `tick_on_render()` / `poll_live_update()` from the lock-free `AudioTelemetrySnapshot`:
  - Compute `float norm = (snap.duration_ms > 0) ? std::clamp(float(snap.elapsed_ms) / float(snap.duration_ms), 0.0f, 1.0f) : 0.0f;`
  - Only invoke `ProgressBar.Progress` + `Widget.NeedsLayout = true` + `Widget.LayoutIfNeeded()` (per `plugin_progress.cpp:620-622`) when `std::abs(norm - g_live.last_progress) >= 0.002f` or `paused` status changes.
  - Format time label (`01:42 / 03:55  •  Vol 85%  •  Playing`) only when the formatted string changes (once per second).

---

## D. On-Console Playback Controls (Toolbox & Quick Deck)

### 1. Music Focus Page (`source/shellui/src/toolbox_xml.cpp:1394-1403`)

Currently `generate_music_focus_xml()` only renders 2 items: `id_music_focus_bgm_mute` and `id_music_focus_art`. Using `ps5ui::Page` (`ps5_settings_ui.hpp:102-142`), we can add responsive, controller-native playback controls:

```cpp
void generate_music_focus_xml(std::string& new_xml) {
  ps5ui::Page page("id_music_focus_page", "MaxHEN Music Player");
  page.root_list_size("1340,740")
      .root_focus("id_music_focus_play_pause")
      .user_custom("id_music_focus_art")
      .button("id_music_focus_play_pause", "Play / Pause",
              "Toggle playback on PS5 AudioOut")
      .button("id_music_focus_next", "Next Track",
              "Skip to the next track in Web Studio queue")
      .button("id_music_focus_prev", "Previous Track",
              "Return to the previous track in Web Studio queue")
      .list("id_music_focus_volume", "Music Volume",
            [](ps5ui::ListBuilder &lb) {
              for (int v = 0; v <= 100; v += 10) {
                const std::string s = std::to_string(v);
                lb.item("id_mf_vol_" + s, s + "%", s);
              }
            },
            "Adjust Remote Music output volume",
            toolbox_val("id_music_focus_volume"))
      .toggle("id_music_focus_bgm_mute", "Mute PS5 Home & Game BGM",
              toolbox_on("id_music_focus_bgm_mute"),
              "Keep 8-channel BGM muted even when browsing the PS5 Home Screen");
  new_xml = page.build();
}
```

- Register `"id_music_focus_volume"` in `toolbox_values.cpp:160` returning `std::to_string((max::shellui::audio::volume() / 10) * 10)`.
- Register `id_music_focus_play_pause`, `id_music_focus_next`, `id_music_focus_prev`, and `id_music_focus_volume` in `source/shellui/src/onpress_overlay.cpp:270-310`.

### 2. Non-Blocking Command Dispatch (ShellUI → Daemon → Web Studio)

**Rule:** `onpress_overlay.cpp` handlers execute on the ShellUI UI thread — **never** call blocking `connect()`/`send()`/`recv()` directly in `OnPress`.

1. **Async Dispatch Queue (ShellUI):**
   - Add `max::shellui::music_focus::enqueue_control(const std::string &json_body)` backed by the background worker thread (using the proven loopback HTTP pattern from `quick_drawer_ui.cpp:357-395`, connecting to `127.0.0.1:9080` with `500 ms` `SO_SNDTIMEO`/`SO_RCVTIMEO` and posting `POST /api/audio/control`).
   - `OnPress` handlers simply push the JSON string to the queue and return `OnPressResult::EarlyReturn` immediately (< 1 µs on UI thread).
2. **Daemon Control Extensions (`http_routes_system.cpp:878-940` & `remote_audio.cpp`):**
   - Add commands to `POST /api/audio/control`:
     - `"toggle"`: toggles `g_paused` (`remote_audio::toggle_pause()`) — immediate audio effect on PS5.
     - `"next"` / `"prev"`: increments atomic `g_remote_cmd_seq` and stores `g_remote_cmd = "next"` / `"prev"`.
   - Include `"remote_cmd_seq":<N>,"remote_cmd":"<str>"` in `GET /api/audio/status` (`http_routes_system.cpp:170-188`).
3. **Bi-Directional Sync in Web Studio (`assets/web_studio/index.html:3367-3390`):**
   - Maintain `let rmLastCmdSeq = 0;` initialized on first status fetch.
   - Inside `rmPump()` (which already polls `GET /api/audio/status` every `120–180 ms`):
     - Sync pause state: if `st.paused !== rmPaused`, update `rmPaused = st.paused`, `$("rmPlayBtn").textContent`, `rmKeepAliveStart/Stop()`, and `rmAudEl.pause()/play()`.
     - Sync volume: if `typeof st.volume === "number"` and user isn't dragging `#rmVol`, sync `$("rmVol").value = st.volume` and `$("rmVolTxt").textContent = st.volume + "%"`.
     - Handle remote track skip: if `st.remote_cmd_seq && st.remote_cmd_seq !== rmLastCmdSeq`, set `rmLastCmdSeq = st.remote_cmd_seq` and dispatch `st.remote_cmd === "next" ? rmNext(false) : $("rmPrevBtn").click()`.
   - Note: Keep `rmPump()` running while paused (it already does — `index.html:3378` only exits if `!st.playing`, and pausing keeps `st.playing === true`), so **Resume**, **Next**, and **Prev** from the PS5 controller work even while paused!

### 3. Optional: In-Game Quick Deck (`source/shellui/src/quick_drawer_ui.cpp`)

`quick_drawer_ui.cpp` already has:
- A background action queue `g_bg_actions` (`quick_drawer_ui.cpp:387-395`)
- Loopback HTTP `:9080` dispatch (`quick_drawer_ui.cpp:357-384`)
- `ActionKind::BgmMute` (`quick_drawer_ui.cpp:58, 94, 341-345`) and `UiTarget::MusicFocus` (`quick_drawer_ui.cpp:69, 118-119`).

Adding an `ActionKind::MusicControl` enum value (`"toggle"`, `"next"`, `"prev"`, `"vol_up"`, `"vol_down"`) lets a user control Remote Music **mid-game** without leaving gameplay (either via a 5th `"Music"` tab in `kTabTitles` or compact rows on the `"Live"` tab).

---

## E. Phased Implementation Plan

| Phase | Scope & Files | Risk | Verification |
| :--- | :--- | :--- | :--- |
| **Phase 1: Thread-Safe Telemetry & Progress Plumbing** | `remote_audio.hpp`, `remote_audio.cpp`, `http_routes_system.cpp`, `shellui_audio.hpp`, `shellui_audio.cpp`, `index.html` (`rmStartControl`) | Low | `GET /api/audio/status` returns `duration_ms`, `elapsed_ms`, `remote_cmd_seq`; `MXAU kCmdMeta` updates `shellui_audio` seqlock; `music_focus_ui.cpp` background poller removes all `fopen`/`stat` from `OnRender_Hook`. |
| **Phase 2: Real-Time 20-Band PCM Spectrum + UI3 Progress Bar** | `shellui_audio.cpp` (256-pt radix-2 FFT + 20-band seqlock), `music_focus_ui.cpp` (20 `UI3.Panel` bars, `UI3.ProgressBar`, time label, cached `MonoMethod*` setters, `tick_on_render`), `prx_overlay.cpp` (hook `tick_on_render`) | Low–Med | Open Music Focus Mode while streaming: verify 60 fps smooth bars reacting to bass/vocals, live progress bar advancing with `mm:ss / mm:ss`, zero stutter when leaving/re-entering page (GC handles freed in `detach_panel`). |
| **Phase 3: On-Console Music Controls + Bi-Directional Sync** | `toolbox_xml.cpp` (`generate_music_focus_xml`), `toolbox_values.cpp`, `onpress_overlay.cpp`, `music_focus_ui.cpp` (async loopback worker), `index.html` (`rmPump` sync) | Low | Test Play/Pause, Next, Prev, Volume, and BGM Mute from DualSense inside Music Focus Mode; verify Web Studio UI reflects pause/volume/track change within ≤ 200 ms. |
| **Phase 4: Web Studio 60 fps Spectrum & Smooth Scrubber** | `assets/web_studio/index.html` (`#rmViz` 76 px HiDPI canvas, 60 fps `rAF` FFT + peak-hold caps, `#rmSeek` drag-lock & gradient fill) | Very Low | Test both Decoded PCM (MP3/WAV) and Live Fallback (FLAC/hi-res) tracks on desktop + mobile browser; verify smooth 60 fps visualizer and glitch-free seeking. |
| **Phase 5 (Optional): In-Game Quick Deck Music Controls** | `source/shellui/src/quick_drawer_ui.cpp` (`ActionKind::MusicControl`) | Low | Open Quick Drawer over a running game and verify Play/Pause, Next/Prev, and Volume work without dropping frames. |

---

## Primary Source Citations

- `source/shellui/include/music_focus_ui.hpp:1-28` — `NowPlayingInfo`, `attach_panel`, `detach_panel`, `poll_live_update`.
- `source/shellui/src/music_focus_ui.cpp:25-63, 85-103, 269-314, 316-445` — UI3 Hero Card layout, `ImageBox.LoadAsync`, `read_now_playing` UI-thread I/O, GC handle pinning.
- `source/shellui/src/shellui_audio.cpp:54-70, 107-220, 331-402` — `127.0.0.1:9081` `MXAU` TCP server, `1024`-sample 48 kHz stereo S16 `sceAudioOutOutput`, 8-ch BGM mute hooks.
- `source/daemon/include/remote_audio.hpp:14-35` & `source/daemon/source/remote_audio.cpp:54-134, 285-405, 416-503` — 960 KB ring buffer, `audio_worker()` relay to `shellui:9081` + `sceAudioOut` fallback, `Status` struct.
- `source/daemon/source/http_routes_system.cpp:170-188, 490-547, 878-940` — `/api/audio/status`, `/api/audio/push`, `/api/audio/cover`, `/api/audio/control`.
- `source/daemon/source/remote_pkg_http.cpp:1536-1595` — `now_playing_set_meta`, `now_playing_set_cover`, `now_playing_clear`, atomic `/data/MaxHEN/now_playing.txt`.
- `source/shellui/src/toolbox_xml.cpp:1394-1403` & `source/shellui/include/ps5_settings_ui.hpp:102-142` — `generate_music_focus_xml` and `ps5ui::Page` fluent builder.
- `source/shellui/src/onpress_overlay.cpp:270-314` & `source/shellui/src/toolbox_values.cpp:160-163` — `id_music_focus_bgm_mute` handler & value provider.
- `source/shellui/src/prx_overlay.cpp:594-613` — `OnRender_Hook` calling `quick_drawer::tick_on_render` (per-frame) and `music_focus::poll_live_update` (interval).
- `source/shellui/src/hook_manifest.cpp:203-206` & `source/shellui/src/hook_page_stack.cpp:58-61, 94-97` — Music Focus enter/exit lifecycle (`set_focus_mode`, `detach_panel`).
- `source/shellui/src/plugin_progress.cpp:292-322, 594-633` & `source/shellui/src/toolbox_hero_ui.cpp:6-10, 130-137, 521-570` — Proven `UI3.ProgressBar`, `UI3.Panel` (`BackgroundColor`), `LayoutIfNeeded`, and background poller patterns.
- `source/shellui/src/quick_drawer_ui.cpp:55-126, 335-395` — Background action queue & non-blocking loopback HTTP `127.0.0.1:9080` dispatch.
- `assets/web_studio/index.html:710-779, 2993-3044, 3220-3426, 3470-3596` — Remote Music UI, `#rmViz`, `rmDecodeTo48k`, `rmStartLiveFallback`, `rmPump`, and controls.
