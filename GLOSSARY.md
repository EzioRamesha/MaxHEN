# MaxHEN Domain Glossary

Shared domain terms and architectural seams for MaxHEN. Architectural vocabulary follows deep-module design (**module**, **interface**, **implementation**, **depth**, **seam**, **adapter**, **leverage**, **locality**).

## Core Domain Modules

- **PkgInstaller**: Daemon-owned deep module responsible for validating package paths, inspecting PKG/SFO metadata (`ContentID`, `TitleID`, category), enforcing the already-installed base-game guard (allowing patches/DLC and explicit `force` reinstalls), and orchestrating installation through a **PkgInstallBackend** seam.
- **PkgInstallBackend**: Seam separating `PkgInstaller` policy from platform-specific installation mechanics. Satisfied by `Ps5AppInstBgftAdapter` (AppInstUtil + `SHELLCORE_AUTH_ID` elevation + BGFT HTTP fallback), `Ps4BgftAdapter` (PS4 BGFT), `ShellUiFallbackAdapter` (legacy ShellUI `pkg_installer` fallback), and `FakePkgInstallBackend` (host tests).
- **WebStudio**: The embedded `:9080` web UI (`assets/web_studio/`, embedded at build time) served by the daemon HTTP server.
- **HttpRouter**: Table-driven HTTP dispatch module that registers `(method, path)` handlers and rejects duplicate route registrations at startup.
- **HttpCodec**: Deep module owning HTTP request/query parsing, JSON escaping/extraction, URL encoding/decoding, and path-traversal guards (`is_safe_abs_path`, `sanitize_pkg_name`).
- **FsTaskQueue**: Async background file-operation module (`PipeRing` + worker) handling copy, move, delete, and ZIP jobs with progress reporting.
- **PkgStream**: Zero-storage direct PKG stream session module coordinating browser chunk uploads with local HTTP delivery to the console installer without deadlocking `stream_init`.
- **PkgMeta**: Binary PSF/SFO and PKG container inspection module (`pkg_meta_reader.hpp/.cpp`) owning `parse_sfo_bytes`, `parse_param_json_bytes`, `read_pkg_metadata_any`, `inspect_pkg_container` (PS4 `CNT` + PS5 `FIH`/`LIH` metadata and entry tables), and `extract_pkg_icon_png`.
- **SaveDataStore**: Root-parameterized deep module (`home_root`, `vault_root`) owning canonical PS4/PS5 save discovery across all four directories (`savedata_prospero`, `savedata_prospero_meta`, `savedata`, `savedata_meta`), directory fingerprinting, TAR archiving/extraction, Save Vault sync/restore, and USB mirroring.
- **GDriveSync**: Google Drive OAuth device-flow and delta auto-sync module that delegates local save operations to `SaveDataStore` and network requests to an **HttpClient** seam (`CurlHttpAdapter` in production, in-memory adapter in host tests).
- **DceSource**: Shared `/dev/dce` flip-counter sampler in `libmax_fps` with an injected `IoctlFn` seam so both `daemon_fps` and ShellUI `prx_overlay` share dual-ABI ioctl probing and `EBADF` recovery.
- **TelemetrySample**: Value struct at the seam between raw PS5 kernel telemetry reads (`Ps5TelemetryAdapter`) and pure overlay metric formatting (`format_overlay_telemetry`).
- **KlogRingAnalyzer**: Deterministic, clock-injected stream-analysis module owning the kernel log ring buffer, `tail()` pagination, SIGSEGV `"normal"` filtering, PFS unmount sliding-window deadlock detection, and snapshot/backup cooldowns, fed by a thin `daemon_klog` I/O adapter.
- **DlQueue**: Daemon-owned background HTTP download queue module (`dl_queue.hpp/.cpp`) with injected download, install, and idle hooks, cleanly separated from `remote_pkg_http.cpp`.
- **AobPattern**: Shared wildcard hexadecimal array-of-bytes parser and matcher (`aob_pattern.hpp/.cpp`) used by both `MemScanner` and `Force120HzPlanner`.
- **ProcessMemory**: Seam separating memory-scanning and cheat-relocation logic from target process reads/writes (`Ps5ProcMemoryAdapter` in production, `InMemoryProcAdapter` in host tests).
- **MemScanner**: Stateful, instance-owned deep module (`mem_scanner.hpp/.cpp`) owning value encoding, initial/next candidate narrowing, wildcard AOB scans, freeze-table maintenance, and atomic cheat JSON export/adoption behind the `ProcessMemory` seam.
- **TargetPatchMemory**: Seam separating 120Hz patch planning from PS5 `dmap`/`mdbg`/`kernel_mprotect` calls (`Ps5DmapMdbgAdapter` in production, `FakePatchMemory` in host tests).
- **Force120HzPlanner**: Deep module (`force_120hz_planner.hpp/.cpp`) owning PS5 firmware `ATTRIBUTE3` offset tables, ShellCore AOB scanning, `ModuleSpace` executable-cave allocation/overlap checks, and GOT-slot patch planning behind `TargetPatchMemory`.
- **RuntimeSupervisorEngine**: Deterministic 5-phase crash-recovery state machine (`runtime_supervisor_engine.hpp/.cpp`) owning lazy `.busy` grace tracking, exponential backoff, and outage notification deduplication behind a **SupervisorHost** seam (`KqueueSupervisorAdapter` in production, `FakeSupervisorHost` in host tests).
- **BrowserFullscreen**: Built-in PS5 Web Browser `1920x1080` fullscreen/restore module (`third_party/browser_fullscreen/`, `browser_fullscreen.hpp/.cpp`) wrapping Hermes/RNPS (`NPXS40036`/`NPXS40003`) & JSC in-memory patching, exposed via `general.browser_fullscreen`, `GET/POST /api/system/browser_fullscreen`, and `BREW_BROWSER_FULLSCREEN` (`0x9000131u`).
- **Ps5PkgBuilder**: Streaming PS5 `\x7FFIH` FPKG builder (`ps5_pkg_crypto.hpp/.cpp`, `ps5_pkg_builder.hpp/.cpp`, `ps5_image_reader.hpp/.cpp`) converting a prepared folder (`sce_sys/param.json`) or `.exfat`/`.ffpkg`/`.ffpfs`/`.ffpfsc` image into a `.pkg` via `GET /api/pkgs/inspect_dir` and `POST /api/pkgs/build`.
