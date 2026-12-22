// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>

/* The listener binds the requested port or, when another process already owns
 * it, the next free port inside this window. Callers advertise
 * pbs_h264_server_port(), not the request. The PS5 payload refuses a second
 * instance before capture (platform/ps5/instance_guard.h), so there the owner
 * is never another PBS. */
#define PBS_H264_PORT_SCAN 10
/* Default dashboard/stream port. 7520-7529 (the port plus its scan window)
 * is unassigned in the IANA registry, has no well-known default user, stays
 * clear of the PS5 homebrew services (loaders 9020/9021/9027, klog 9081,
 * DPI 9090/12800, FTP 1337/2121) and sits below 10000, where FreeBSD starts
 * its ephemeral ports. 9999 was IANA-assigned and its window reached 10008. */
#define PBS_HTTP_DEFAULT_PORT 7520
/* RTP only: a sender that falls this far behind live treats the backlog as
 * stale, jumps to the newest frame and asks capture for a fresh IDR instead of
 * replaying lag. A shorter stall keeps the queued frames. */
#define PBS_H264_RTP_MAX_BACKLOG 6
int pbs_h264_server_start(int port, int width, int height, const unsigned char *sps, size_t sps_len,
                           const unsigned char *pps, size_t pps_len);
int pbs_h264_server_start_at_rate(int port, int width, int height, int fps,
    const unsigned char *sps, size_t sps_len, const unsigned char *pps, size_t pps_len);
/* 44-byte streaming WAV header (IEEE float, 32-bit, unknown length) served
 * before the PCM blocks of /audio.wav. Exposed for host tests. */
void pbs_wav_header(unsigned char out[44], int channels, int rate);
/* Port actually bound by the running listener, 0 when it is not running. */
int pbs_h264_server_port(void);
int pbs_h264_publish(const void *data, size_t length, uint32_t pts);
int pbs_audio_publish(const void *data, size_t length, uint32_t pts);
void pbs_audio_configure(const char *codec, int channels, int rate);
int pbs_h264_server_running(void);
/* Capture thread: consume client requests and periodic encoder refreshes. */
int pbs_h264_take_keyframe_request(void);
void pbs_h264_server_stop(void);
/* Call from the capture thread after stop, before the payload can unload. */
void pbs_h264_server_wait(void);
void pbs_h264_discontinuity(void);
int pbs_h264_take_restart_request(void);
/* Only enable on backends that can reopen all advertised capture profiles. */
void pbs_h264_enable_profiles(void);
void pbs_h264_enable_profile_mask(unsigned mask);
int pbs_h264_take_profile_request(int *height);
void pbs_h264_profile_failed(void);
