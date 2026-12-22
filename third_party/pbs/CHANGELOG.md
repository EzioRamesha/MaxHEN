# Changelog

Notable changes to PBS Payload. `VERSION` at the repository root holds the
numeric version; a release tag may add a suffix (`v0.2.0-beta.1`).

## Unreleased

### PS4 14.02: kernel writes were silent no-ops, PT_ATTACH failed with EPERM

- `PT_ATTACH` on 14.02 returned `EPERM` even though every gate site logged
  "armed" and the loader credentials were adopted. The cause was not a missing
  patch: the payload SDK's `KERNEL_ADDRESS_COPYIN` resolves to a kernel-to-user
  copy helper on this firmware (`+0x2be430`), so `kernel_copyin()` copied in the
  wrong direction. The kernel text was never written and the caller's source
  buffer was overwritten instead, which is why gate arming "verified" its own
  clobbered bytes and reported six armed sites while nothing changed. Every
  other kernel write — credential elevation included — was equally inert.
- `platform/ps4/system/kernel_write.c` locates the real `copyin` next to the
  SDK's `copyout` entry and re-points the SDK global before the first kernel
  write. The match is the `push rbp; mov rbp,rsp; mov r10,rsi; add r10,rdx;
  cmp r10,rsp` prologue plus the qword `rep movs` body that the neighbouring
  `copyinstr` does not have, so `copyin` and `copyinstr` are never confused. No
  firmware offset is used; discovery fails closed and the control phase refuses
  to attach rather than patching blind.
- `pbs_ps4_gates_arm` keeps a copy of the intended bytes, asserts the source
  buffer survived the write, then re-reads the kernel and compares against that
  copy. A wrong-direction copy can no longer be mistaken for a successful patch.
- Result on hardware (fw `0x14020001`, cold start, empty `/data/pbs`, no
  ps4debug-NG): `copyin` repointed `+2be430 -> +2bdd40`, ptrace identity
  adopted, all six gate sites armed, `SetStaticInfo(21)` / `OpenVideoEx` /
  `Start` all `0x0`, and `/video.h264` decoded 3591 frames over 62 s at 58 fps
  with an empty `problems.txt`.

### PS4 credential lifecycle

- `pbs_ps4_cred_elevate` now records that the identity differs from its backup
  before the first setter runs. A failure part-way (for example the caps setter
  rejecting after the authid was already installed) rolls the applied fields
  back instead of returning `-1` with `SCE_AUTHID_SYSCORE` still in place.
- A rollback that fails itself leaves the change pending rather than dropping
  it, so the next elevate or restore retries it, and a pending rollback no
  longer makes elevate report "already elevated".
- The control phase hands the loader identity back on every exit that keeps no
  capture session, and at the end of a retained session, after the tracee is
  released. A retained session keeps the identity for its ptrace-class calls.
- `tests/ps4/system/credentials_rollback.c` exercises the real setters against
  an in-process identity and asserts the authid and caps fields after a failed
  adoption and after an interrupted rollback; it fails on the previous code.

### PS4 firmware coverage

- Record a fresh read-only dump from a 14.02 console, then discover a second
  live 14.02 kernel-code variant during the 720p smoke. The earlier dump used
  ACMGR `+0x3b3830` and gates `+0x3673f5`/`+0x3678e1`; the smoke used the
  eight-byte `mov rax, 1; ret` ACMGR stub at `+0x3b3ba0` and gates
  `+0x367765`/`+0x367c51`. Runtime discovery recognizes and fully validates
  both stub encodings, so no ledger offset is used by the production path.
- Runtime discovery now also locates the four `kern_ptrace` `PT_ATTACH` gates
  that the original two-site scan ignored: the credential-check pair in the
  attach path, the SCE no-debug `jne` guard at `proc+0x432`, and the authid
  OR-gate. Each is only armed when its signature matches exactly once and its
  relative target lands inside the kernel text; a firmware without them simply
  arms the two original sites.

## v0.4.0-beta.11 — 2026-11-29

Beta, pre-release. The PS5 virtual controller initializes libScePad at startup,
before the capture, so connecting a pad mid-stream no longer crashes the payload.

### PS5 controller

- libScePad is now loaded and initialized once at startup, before the payload
  attaches to SceRemotePlay, instead of when a viewer connects the pad. Run from
  the viewer's connect, `scePadInit` contended with the active capture session
  and took the payload down: a FW 10.40 report streamed at 1440p until the pad
  was connected, and the last fsynced `controller.log` line was
  `Calling scePadInit`. The startup initialization is covered by the
  registration breaker; if it fails the controller is unavailable for that run
  and a later connect never retries the initialization while the capture is
  active. `inject.txt` now logs `Controller library init before capture`.

## v0.4.0-beta.10 — 2026-11-29

Beta, pre-release. Legacy FW 4.03/4.50 OpenVideo now takes the synthetic
request path, and automatic 1440p downgrades on any output carrying the `0x40`
reject-1440p bit.

### PS5 capture

- FW 4.03 (`0x04030000`, issue #42) and FW 4.50 (`0x04500005`, issue #41)
  OpenVideo `0x81950001`: their exact-profile constructor request is rejected by
  the Avcap2 service, exactly as on FW 9.40 and 5.50 (issue #12). A 4.03 report
  shows PBS's constructor request is byte-identical to the native one in memory
  (diff=0) yet rejected, so it is the request *shape* the service refuses, not a
  missing field. These firmwares now take the synthetic beta.3-style request
  path that opens on 9.40/5.50, selected by a new `pbs_ps5_prefer_synthetic_request`.
- Opportunistic native-descriptor reuse on legacy firmware: when the memory scan
  finds a live native request for the same geometry whose kind is 1 and whose
  four descriptor slots (request+kind+0x18/0x20/0x38/0x40) are non-null, PBS
  copies that mode group instead of clearing it to kind=0, so OpenVideo sees the
  live in-process descriptors; otherwise it keeps the kind=0 request. The
  request log reports `reuse-native-descriptors` or `reuse-disabled`.
- Automatic 1440p now downgrades to 1080p on any output whose video-out mode
  carries the `0x40` bit, not only two hardcoded firmware/mode pairs. A FW11.60
  tester console reported `0x144` (4K bit set, so the previous rule kept 1440p)
  and OpenVideo rejected it with `0x81950008`. The `0x40` bit separates every
  known-rejecting mode (`0x44`, `0x140`, `0x144` on FW11.60/12.40/12.70) from
  the 4K modes that accept 1440p (`0x138`, `0x13c`). Automatic startup only;
  explicit 1440p/4K requests are unaffected.

## v0.4.0-beta.9 — 2026-11-29

Beta, pre-release. Exact profiles for PS5 4.03 and 4.50, and automatic 1080p
for every non-4K output, including modes games switch to (such as `0x44`).

### PS5 capture

- Any video-out mode without the 4K bit (0x100) now starts at 1080p. A
  FW11.60 console reported 0x44 while a game was running (0x14 from the home
  screen), was asked for 1440p, got 0x81950008 and quit. The low bits follow
  the game's output state, so only the 4K bit decides now.
- FW 4.50 (`0x04500005`) has an exact profile (issue #37). Two independent
  dumps render the same profile, byte for byte the 4.51 one apart from the
  firmware ID. The SceAvCapture resolution table was read from the 4.50 dump
  itself (480 to 1920, then 3840: no 1440p entry), so 4.50 offers 720p, 1080p
  and 2160p, starts at 1080p in automatic mode, and an explicit 1440p request
  answers 422 without touching the capture.
- FW 4.03 (`0x04030000`) has an exact profile too, generated from its own
  dump: same layout as 4.50/4.51, and the same measured resolution table
  (720p, 1080p and 2160p; no 1440p).

## v0.4.0-beta.8 — 2026-11-29

Beta, pre-release. Standard `/video.h264` and `/audio.wav` endpoints, the
automatic 1080p fix for 13.60 displays that report mode `0`, and logs that
survive a console crash.

### Streaming

- Add `/video.h264` (plain Annex B, SPS/PPS before every IDR) and `/audio.wav`
  (float PCM after a streaming WAV header), so go2rtc, Home Assistant, Frigate,
  VLC, ffmpeg and OBS read PBS directly without a bridge script (issue #31).
  Both reuse the live ring, count against the 8 media clients and close on an
  encoder restart. The README no longer calls `/frames` MJPEG: it is H.264.

### PS5 capture

- Treat a video-out mode read as `0` like the other 1080p-class outputs
  (issue #30): FW 13.60 consoles on 1080p monitors and capture cards report
  `0`, and beta.7 kept the automatic 1440p request there, which failed with
  `0x81950008`. A failed query still never reaches this check, and every 4K
  output on file reports the `0x100` bit.

### Reliability and diagnostics

- fsync the new `/data/pbs` folder, the session report, `problems.txt`,
  `session.state` and `controller.log`, so a console crash no longer erases
  the folder and the evidence (#29).
- Controller registration breaker: if a run dies while registering the
  virtual pad, the next launches keep the controller off until the payload is
  started with `controller` (#29).

## v0.4.0-beta.7 — 2026-11-28

Beta, pre-release. FW 11.00 support, a firmware-independent automatic 1080p
choice, one payload instance per console and a structured session report.

### PS5 capture

- Build FW 5.50 (`0x05500008`) requests with the proven synthetic path instead
  of the firmware constructor constants. The exact profile from the dump is
  kept for geometry, but hardware reported in issue #12 rejects the
  constructor-built request with `0x81950001` on every attempt — the same
  signature FW 9.40 showed before the beta.3 synthetic request was adopted.
  The runtime log now says `synthetic-constructor-fallback` for both firmwares.
- Add the exact FW 11.00 profile (`0x11000043`, issue #20): request `0x2e0`,
  kind `0x1a0`, constructor `0x57418`. The dump yielded no constructor
  initializers, so 11.00 opens through the synthetic request path. Other 11.00
  builds stay refused.
- Choose 1080p for the automatic profile from the video-out mode the admitted
  session reads right before `OpenVideo`, on every firmware. The preflight query
  fails on 13.20 and 13.60 ("Preflight videoOutMode unavailable"), so the
  previous 13.60 fix started every 13.60 console at 1080p, 4K TVs included.
  Now a 1080p-class output (`0x10`, `0x14`: issues #15, #20) releases the
  admission before any `OpenVideo` and retries once at 1080p, while 4K outputs
  (`0x138`, `0x13c`) keep 1440p. The 12.40/12.70 pairs and the conservative
  10.01/13.42 startup are unchanged. A test replays every hardware report on
  file against this decision.
- An exact profile without constructor initializers now uses the synthetic
  request instead of being refused at runtime; a malformed catalogue is still
  refused.
- Live streaming no longer needs `/data/pbs/h264.stream` to be writable: that
  diagnostic file is only opened for timed captures.

### Reliability and diagnostics

- Move the default dashboard/stream port from 9999 to **7520** (PS4 and PS5).
  9999 is IANA-assigned and its ten-port scan window reached 10008, inside
  FreeBSD's ephemeral range (10000+). 7520-7529 is unassigned, has no
  well-known default user and avoids the PS5 homebrew ports (9020/9021/9027,
  9081, 9090, 12800, 1337, 2121). Pass `9999` as the last argument to keep the
  old address. The PS5 single-instance guard moves from 39999, which an
  outgoing connection could hold, to loopback 7530.
- Refuse a second PBS instance. A second injection used to move to the next
  HTTP port, attach to SceRemotePlay again, borrow the first instance's
  resource callback and send `ChangeState(STOP)` for its feature on cleanup.
- `inject.txt` is now a per-session report modelled on macOS crash reports:
  header, timeline sections per capture attempt, summary with the first
  problem and a hint, and a `Crash` block on fatal signals. The previous four
  sessions are kept as `inject.1.txt`…`inject.4.txt`; nothing grows across
  launches any more (one report had passed 225k lines).
- New `problems.txt` index and `session.state` marker for PS5; the next launch
  reports whether the previous session crashed or never finished.
- Decode PS5 codes `0x81950001`, `0x81950008`, `0x80c78000` and `0x819b0007`
  in reports and in `tools/diagnose_ps4_log.py`.
- Name an unwritable `/data/pbs` (a file in its place, storage full) in a
  notification instead of exiting silently.
- Controller: breadcrumb lines before the export lookup and `scePadInit`, so the
  FW 12.00 controller crash from issue #9 can be located.

### Tooling

- `tools/generate_ps5_offsets.py` keeps constructor initializers when it
  re-reads a profile, and validates their sizes and count; `--infer` drops them
  on purpose. The two generator tests that failed on master pass again.

## v0.4.0-beta.2 — 2026-11-07

Beta, pre-release. Changes since `v0.4.0-beta.1`: PS5 capture now runs through
a detached worker and does not retry a rejected `OpenVideo` in the same payload
execution; the virtual controller survives viewer reconnects until shutdown.

### PS5 capture

- Boot a private RPC worker inside `SceRemotePlay`, then detach ptrace. The
  bootstrap resolves its exports by name, allocates its own RW mapping and
  switches it to RX; it uses no firmware offsets and does not overwrite
  executable padding. Sustained capture is refused if the worker cannot start.
  Shutdown sends the worker exit command, joins it and releases the mapping.
- Quarantine a failed `OpenVideo`. A successful `STOP`/`ClearCallback`/
  `Terminate` sequence proves only that PBS released its public objects, not
  that the backend freed the encoder slot, so a retry could keep returning
  `0x80c78000`. The payload now reopens capture only after it owned and closed
  a real video handle in the same execution.
- Remove the automatic 1080p retry after a `0x81950008` rejection. For the
  automatic 1440p profile on 10.01 (`0x10010000`), start at 1080p before the
  first open instead; explicit 1440p and 4K requests are unchanged.
- Find and validate the native `SceRemotePlay` request in target memory for the
  requested geometry, feature, usage, resolution and frame-rate mode. This
  release logs the result in `inject.txt` with reuse disabled: the payload
  still builds its synthetic request.
- Record the deterministic constructor writes for all 24 exact PS5 profiles as
  per-field initializers, with the generator refusing dynamic or conflicting
  stores. Exact profiles now apply these firmware-native constants before
  overwriting caller-owned resolution, feature, frame-rate, rate and video-mode
  fields. Family fallbacks remain explicitly synthetic in the runtime log.
- Treat ResourceArbitrator `0x819b0007` as an already-registered callback:
  continue with a borrowed registration and, if PBS's RUNNING transition
  succeeds, balance it with STOP without clearing another owner's callback.

### Controller

- Keep the virtual PS5 controller device for the payload lifetime. A viewer
  disconnect only ends the session; `connect` reuses the existing device and
  `pbs_input_shutdown()` performs the final delete after the input thread has
  stopped. This removes the repeated `AddDevice`/`DeleteDevice` churn that
  exhausted the `libScePad` device pool across reconnects. Process privilege is
  retained until the same shutdown.
- Use the positive module handle returned by `sceKernelLoadStartModule()`
  directly. This fixes firmwares such as 10.60 where `libScePad` loads as
  `0x2023` but an immediate lookup by basename still fails.
- Quarantine a virtual device after `InsertData` fails. Reconnect is disabled
  for that payload execution, while final shutdown can still delete the known
  device ID without blind retries or pool churn.

### Worker and tooling

- Raise the worker RPC copy limit to 2 MiB and use inline byte-copy helpers in
  the relocated remote blob, so large frame reads do not depend on compiler
  helpers outside the mapping.
- Add the PS5 worker, request-template matcher and shared PS4 worker sources to
  both build scripts.
- Extend the offline suite with PS5 worker boot/shutdown, 24-profile request
  signature and initializer checks, capture quarantine tests and persistent
  controller lifecycle tests.
- Preserve and quarantine worker state after ambiguous `pthread_create`,
  unreadable thread handles, uncertain RPC exit or failed cleanup. A second
  bootstrap cannot overwrite a possibly live mapping, and late boot failures
  no longer cause a second detach in the caller.
- When capture uses the in-target worker, dependency diagnostics record export
  RVAs without reading module text. This avoids faulting the worker on
  execute-only mappings while preserving the RPC channel required for cleanup.

### Known limits

- The PS5 worker bootstrap and native request matcher are covered by host-side
  tests; a console smoke test remains the final step before publishing the build.

## v0.2.0-beta.1 — 2026-10-29

Beta, pre-release. First release of the 0.2.0 line: both console payloads build
from this tree and the PS5 side ships 20 measured firmware profiles.

### Assets

| Asset | Platform | Loaded on |
| --- | --- | --- |
| `PBS-Payload-0.2.0-beta.1-ps5.elf` | PS5 | PS5 |
| `PBS-Payload-0.2.0-beta.1-ps4.elf` | PS4 | PS4 11.00 worker backend |

Each asset ships with a `.sha256` sidecar and `SHA256SUMS.txt` covers the whole
version.

### PS5 firmware coverage

Every profile is disassembled from a memory dump of the running console: the
Avcap2 request geometry comes from `libSceAvcap2.sprx.prefix.bin`, the
RemotePlay constructor from the `SceRemotePlay` EBOOT. Nothing is guessed from a
neighbouring version.

| Release | Firmware | Request | `kind` |
| --- | --- | --- | --- |
| 3.20 | `0x03200004` | `0x218` | `0xe8` |
| 4.00 | `0x04000042` | `0x230` | `0x100` |
| 4.51 | `0x04510001` | `0x230` | `0x100` |
| 6.02 | `0x06020004` | `0x2a8` | `0x168` |
| 7.20 | `0x07200005` | `0x2a8` | `0x168` |
| 8.40 | `0x08400005` | `0x2a8` | `0x168` |
| 9.20 | `0x09200005` | `0x2b0` | `0x168` |
| 9.40 | `0x09400008` | `0x2b0` | `0x168` |
| 10.01 | `0x10010000` | `0x2b8` | `0x188` |
| 10.60 | `0x10600006` | `0x2b8` | `0x188` |
| 11.20 | `0x11200005` | `0x2e0` | `0x1a0` |
| 11.40 | `0x11400005` | `0x2e0` | `0x1a0` |
| 11.60 | `0x11600005` | `0x2e0` | `0x1a0` |
| 12.00 | `0x12000043` | `0x2e0` | `0x1a0` |
| 12.40 | `0x12400009` | `0x2e0` | `0x1a0` |
| 12.70 | `0x12700001` | `0x2e0` | `0x1a0` |
| 13.00 | `0x13000040` | `0x2e0` | `0x1a0` |
| 13.20 | `0x13200006` | `0x2e0` | `0x1a0` |
| 13.42 | `0x13420000` | `0x2e8` | `0x1a8` |
| 13.60 | `0x13600007` | `0x2e8` | `0x1a8` |

Between the measured anchors, releases whose Avcap2 geometry is unchanged are
served by an audited family range instead of being refused:

| Family | Anchor | Releases accepted without their own profile |
| --- | --- | --- |
| 6.02–8.40 | `602` | 6.50, 7.00, 7.01, 7.40, 7.60, 7.61, 8.00, 8.20 |
| 9.20–9.40 | `920` | — |
| 10.01–10.60 | `1001` | 10.20, 10.40 |
| 11.40–12.70 | `1160` | 12.02, 12.20, 12.60 |
| 13.40–13.60 | `1360` | 13.40 |

Deliberately refused until a dump exists: **9.00**, **9.60**, **11.00**,
**14.00** and **14.10**. A wrong request size is not a soft failure, so an
unknown geometry never borrows another release's. 3.20, 4.00, 11.20, 13.00 and
13.20 are also exact-only: another build of the same release is refused rather
than served with a geometry it was never measured on.

### PS5 dump and ledger tooling

- `payload/build.ps1 -Platform PS5 -Kind dump` builds the dump payload
  (`build/pbs-ps5-dump.elf`) that saves the module images a profile is derived
  from, including `libSceAvcap2.sprx.prefix.bin` and the `SceRemotePlay` EBOOT;
  `payload/build.sh ps4 dump` produces the PS4 offset report the PS4 ledger is
  filled from.
- `tools/generate_ps5_offsets.py` turns a dump archive into a profile, reports
  archives whose name disagrees with the firmware they contain, and refuses
  ambiguous or conflicting images instead of picking one.
- `tools/data/ps5_firmware_offsets.json` records the evidence behind every
  profile; `tools/ps5_firmware_table.py --check` fails when the ledger, the
  profiles, `registry.c`, the family ranges and the public release catalog drift
  apart. `--list`, `--unknown`, `--compare` and `--write` inspect and regenerate
  the tables in `docs/PS5_FIRMWARE_OFFSETS.txt`.

### PS4

- Remote AVCap worker backend: reads video through exported
  `sceVshAvcapReadVideo`, no private ring offsets.
- Dynamic layout: kernel gate addresses are discovered from executable ELF
  segments and checked instruction context, the trampoline from live import
  padding; missing or ambiguous layouts are refused before any patch is applied.
- Diagnostics: admission probe, latch bypass, budget unlock, VENC journal,
  daemon dump, capture snapshot and privacy mask.
- 6.72 hardware support: runtime layout discovery, 720p60 worker backend and
  mmap placement validated at 720p; the older MiraLoader NOP signature is
  accepted explicitly, and the same ELF serves both generic and 6.72 layouts.
- Per-firmware offset table (`tools/data/ps4_firmware_offsets.json`) where an
  unmeasured field stays unmeasured, so a zero can never pass for an offset.

### Streaming and viewer

- H.264 capture with 720p, 1080p and 1440p profiles in 60 fps mode; the PS5
  picks 1080p at runtime for an observed 1080p output mode and explicit
  arguments override that choice.
- HTTP streaming with RTP packetization, capture restart and discontinuity
  handling.
- The HTTP server no longer blocks the start when its default port is taken: it
  scans the next ten ports and logs which one it bound.
- A stalled viewer no longer poisons the RTP stream: the sender detects a
  backlog, asks for a keyframe and resumes from an IDR.
- Periodic keyframe refresh and improved jitter recovery.
- Built-in browser viewer and dashboard; the owner banner is opt-in
  (`PBS_WEB_LOGO=1`) and off by default, so `/banner.png` answers 404 in a
  default build.

### Build, CI and release

- `release.yml`: validate the version against `VERSION`, build both payloads,
  verify every downloaded asset against its `.sha256`, register the version in
  the Seregon Store and publish the GitHub release. A run without `publish`
  stops at a draft.
- `verify.yml`: offline PS4 regression on the host plus optional PS4/PS5
  cross-builds.
- SDK provisioning without developer-specific paths: a preinstalled SDK, a
  repository archive variable, or a shallow clone of the upstream SDK.
- PS5 ELF validation (`tools/verify_ps5_elf.py`) runs on every build.

### Known limits

- PS4 hardware capture is validated on 6.72 (fw `0x06720001`, 720p60 worker
  backend, mmap placement), 11.00 (180 s sessions, ~59.9 fps, decoded recording)
  and 14.00 (fw `0x14008001`, 720p, runtime-discovered layout, Avcap
  Init/Open/Start `0x0`, HTTP streaming), all at 720p. Other PS4 firmwares remain
  unverified and PS4 audio is disabled.
- PS5 profiles are verified by offline disassembly and bounds checks; a console
  smoke test is still the last step for each release. 4.00 was promoted from
  experimental to measured on 2026-10-29 after its dump was re-checked
  instruction by instruction, and it has the same remaining step.
- Native 4K, 120 fps and zero latency are not supported claims. The 60 Mbit/s
  encoder budget is a ceiling, not a guaranteed bitrate.
