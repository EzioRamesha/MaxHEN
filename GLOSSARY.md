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
- **PkgMeta**: Binary SFO and PKG header reader extracting `TitleID`, `ContentID`, title name, category, and icon/size metadata.
- **SaveDataStore**: Root-parameterized deep module (`home_root`, `vault_root`) owning canonical PS4/PS5 save discovery across all four directories (`savedata_prospero`, `savedata_prospero_meta`, `savedata`, `savedata_meta`), directory fingerprinting, TAR archiving/extraction, Save Vault sync/restore, and USB mirroring.
- **GDriveSync**: Google Drive OAuth device-flow and delta auto-sync module that delegates local save operations to `SaveDataStore` and network requests to an **HttpClient** seam (`CurlHttpAdapter` in production, in-memory adapter in host tests).
- **DceSource**: Shared `/dev/dce` flip-counter sampler in `libmax_fps` with an injected `IoctlFn` seam so both `daemon_fps` and ShellUI `prx_overlay` share dual-ABI ioctl probing and `EBADF` recovery.
- **TelemetrySample**: Value struct at the seam between raw PS5 kernel telemetry reads (`Ps5TelemetryAdapter`) and pure overlay metric formatting (`format_overlay_telemetry`).
- **KlogRingAnalyzer**: Deterministic, clock-injected stream-analysis module owning the kernel log ring buffer, `tail()` pagination, SIGSEGV `"normal"` filtering, PFS unmount sliding-window deadlock detection, and snapshot/backup cooldowns, fed by a thin `daemon_klog` I/O adapter.
