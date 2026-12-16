/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Shared loopback wire protocol ("MXAU") between daemon remote_audio and
 * ShellUI audio relay (127.0.0.1:9081).
 */
#pragma once

#include <stdint.h>

#define MAX_AUDIO_RELAY_PORT 9081u
#define MAX_AUDIO_RELAY_MAGIC 0x4D584155u /* "MXAU" */

#define MAX_AUDIO_RELAY_CMD_PCM 1u
#define MAX_AUDIO_RELAY_CMD_VOL 2u
#define MAX_AUDIO_RELAY_CMD_STOP 3u
#define MAX_AUDIO_RELAY_CMD_META 5u

#pragma pack(push, 1)
typedef struct max_audio_relay_header {
  uint32_t magic;
  uint32_t cmd;
  uint32_t len;
} max_audio_relay_header_t;

typedef struct max_audio_relay_meta {
  uint64_t elapsed_ms;
  uint64_t duration_ms;
  uint8_t playing;
  uint8_t paused;
  uint8_t volume;
  uint8_t reserved;
} max_audio_relay_meta_t;
#pragma pack(pop)
