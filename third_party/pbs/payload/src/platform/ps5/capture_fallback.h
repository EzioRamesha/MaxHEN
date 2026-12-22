// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

/* Some firmware/output-state combinations reject an automatic 1440p
 * request. Prefer 1080p on the first open: a rejected attempt can leave the
 * encoder locked even after clearing the callback.
 *
 * 1080p-class outputs: any GetVideoOutMode value without the 4K bit (0x100).
 * Observed on hardware: 0x10 on a 1080p monitor (FW13.60, issue #15), 0x14 on
 * a 1080p display (FW11.00, issue #20), 0 on 1080p monitors and capture cards
 * (FW13.60, issue #30) and 0x44 on FW11.60 while a game ran (the same console
 * reported 0x14 from the home screen), all rejecting 1440p with 0x81950008
 * while 1080p opens. The low bits change with the game's output state (HDR,
 * refresh rate), so they are not matched one by one: only the 4K bit decides.
 * Every 4K output on file reports it (0x138, 0x13c, 0x140, 0x144). The console
 * renders at the output resolution, so a 1440p capture of a non-4K output only
 * upscales: choosing 1080p loses nothing, and a rejected 1440p attempt ends
 * the session.
 *
 * Callers pass a value only after GetVideoOutMode succeeded: a failed query
 * never reaches these checks, so 0 is a real "no mode bits" answer here. */
static inline int pbs_ps5_output_is_1080_class(uint32_t video_mode) {
  return (video_mode & 0x100u) == 0u;
}

/* Bit 0x40 marks an output state that rejects an automatic 1440p open even on
 * a 4K-class output. This is a cross-firmware pattern, not a decoded enum: on
 * every hardware report on file the 4K modes that carry it rejected 1440p with
 * 0x81950008 (FW11.60 0x144 and 0x44 while a game ran, FW12.40 0x140, FW12.70
 * 0x144), and the 4K modes without it accepted 1440p (0x138, 0x13c on FW12.00,
 * 13.20 and 13.60). It separates the known-rejecting modes from the
 * known-working ones exactly, so it replaces the earlier per-firmware
 * (mode == 0x140 | 0x144) special cases. Automatic startup only: an explicit
 * 1440p/4K request never consults this, and a 1440p capture of a non-4K output
 * only upscales, so defaulting those outputs to 1080p loses nothing. */
static inline int pbs_ps5_output_rejects_1440(uint32_t video_mode) {
  return (video_mode & 0x40u) != 0u;
}

/* Firmwares whose reports show an automatic 1440p rejection without a usable
 * video-out mode. They start at 1080p regardless of the mode, pending hardware
 * logs. FW10.01: the supplied log shows the first OpenVideo rejected. FW13.42:
 * a user reported 0x81950008 without request parameters; it shares the
 * FW13.60 native request layout (verified against both memory dumps).
 * Explicit 1440p/4K requests are unaffected. */
static inline int pbs_ps5_prefer_1080_without_mode(uint32_t firmware) {
  return firmware == 0x10010000u ||
         firmware == 0x13420000u;
}

/* Prefer 1080p for an automatic 1440p startup when the firmware reports no
 * usable mode, the output is 1080p-class (no 4K bit), or the output carries
 * the 0x40 reject-1440p bit (4K-class modes 0x140/0x144 and the 1080p-class
 * 0x44 observed rejecting 1440p across FW11.60/12.40/12.70). */
static inline int pbs_ps5_prefer_1080_before_open(
    uint32_t firmware, uint32_t video_mode) {
  return pbs_ps5_prefer_1080_without_mode(firmware) ||
         pbs_ps5_output_is_1080_class(video_mode) ||
         pbs_ps5_output_rejects_1440(video_mode);
}

/* On these firmwares the exact profile's constructor-built request is rejected
 * by the Avcap2 service with 0x81950001 (Avcap2RequestRejected), while the
 * synthetic beta.3-style request opens on the same console: FW 9.40 and 5.50
 * (issue #12), FW 4.03 (issue #42) and FW 4.50 (issue #41) all show it. Their
 * exact profiles skip the constructor initializer catalogue and build the
 * synthetic request instead. The native request found in memory for these
 * firmwares carries a kind=0 mode group (no descriptors), so this is a request
 * shape the service accepts, not a missing-descriptor case. */
static inline int pbs_ps5_prefer_synthetic_request(uint32_t firmware) {
  return firmware == 0x09400008u || firmware == 0x05500008u ||
         firmware == 0x04030000u || firmware == 0x04500005u;
}

/* The preflight GetVideoOutMode runs before Initialize and fails on several
 * firmwares (13.20 and 13.60 logs: "Preflight videoOutMode unavailable"); the
 * admitted session reads it reliably right before OpenVideo. When that late
 * value prefers 1080p, nothing has been opened yet: release the admission and
 * retry once at 1080p. This is the only reopen allowed without a closed video
 * handle, because no OpenVideo was attempted. */
static inline int pbs_ps5_can_downgrade_before_open(
    int automatic, int width, int height, uint32_t firmware,
    uint32_t video_mode) {
  return automatic && width == 2560 && height == 1440 &&
         pbs_ps5_prefer_1080_before_open(firmware, video_mode);
}

/* Successful STOP/ClearCallback/Terminate calls prove only that PBS released
 * the public objects it acquired. They do not prove that a rejected OpenVideo
 * released every backend encoder slot. Reopen only after this execution owned
 * and closed a real video handle. */
static inline int pbs_ps5_can_reopen_capture(
    int cleanup_complete, int remote_asserted,
    int opened_session, int server_running) {
  return cleanup_complete && !remote_asserted &&
         opened_session && server_running;
}
