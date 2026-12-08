/* Copyright (C) 2026 MaxHEN / LightningMods */

#include "bootstrap_payload.h"

#include <max/log.h>

#include <stdint.h>
#include <stdlib.h>

#include "LzmaLib.h"

#define LZMA_CLI_HEADER_SIZE 13

#ifndef MAXHEN_BOOTSTRAPPER_LZMA
#define MAXHEN_BOOTSTRAPPER_LZMA "../../bin/bootstrapper.elf.lzma"
#endif
#ifndef MAXHEN_BOOTSTRAPPER_SIZE
#define MAXHEN_BOOTSTRAPPER_SIZE "../../bin/bootstrapper.elf.lzma.size"
#endif
#ifndef MAXHEN_BOOTSTRAPPER_SHA1
#define MAXHEN_BOOTSTRAPPER_SHA1 "../../bin/bootstrapper.elf.sha1"
#endif

__asm__(".intel_syntax noprefix\n"
        ".section .data\n"
        ".global maxhen_compressed\n"
        ".type   maxhen_compressed, @object\n"
        ".align  16\n"
        "maxhen_compressed:\n"
        ".incbin \"" MAXHEN_BOOTSTRAPPER_LZMA "\"\n"
        "maxhen_compressed_end:\n"
        ".global maxhen_compressed_size\n"
        ".type  maxhen_compressed_size, @object\n"
        ".align  4\n"
        "maxhen_compressed_size:\n"
        ".int    maxhen_compressed_end - maxhen_compressed\n"
        ".global maxhen_decompressed_size\n"
        ".type   maxhen_decompressed_size, @object\n"
        ".align  16\n"
        "maxhen_decompressed_size:\n"
        ".incbin \"" MAXHEN_BOOTSTRAPPER_SIZE "\"\n"
        ".byte 0\n"
        ".global maxhen_sha1_hex\n"
        ".type   maxhen_sha1_hex, @object\n"
        ".align  16\n"
        "maxhen_sha1_hex:\n"
        ".incbin \"" MAXHEN_BOOTSTRAPPER_SHA1 "\"\n"
        ".byte 0\n");

extern uint32_t maxhen_compressed_size;
extern uint8_t maxhen_compressed[];
extern uint8_t maxhen_decompressed_size[];
extern uint8_t maxhen_sha1_hex[];

size_t bootstrap_payload_expected_size(void) {
  char *end = NULL;
  const unsigned long n =
      strtoul((const char *)maxhen_decompressed_size, &end, 10);
  if (end == (char *)maxhen_decompressed_size || n == 0)
    return 0;
  return (size_t)n;
}

bool bootstrap_payload_expected_sha1(uint8_t digest[SHA1_DIGEST_SIZE]) {
  return sha1_parse_hex((const char *)maxhen_sha1_hex, digest);
}

bootstrap_payload_status bootstrap_payload_decompress(uint8_t **out,
                                                      size_t *out_size) {
  if (!out || !out_size)
    return BOOTSTRAP_PAYLOAD_INVALID;
  *out = NULL;
  *out_size = 0;

  if (maxhen_compressed_size <= LZMA_CLI_HEADER_SIZE)
    return BOOTSTRAP_PAYLOAD_INVALID;

  const size_t expected = bootstrap_payload_expected_size();
  if (expected == 0)
    return BOOTSTRAP_PAYLOAD_INVALID;

  uint8_t *buf = (uint8_t *)malloc(expected);
  if (!buf)
    return BOOTSTRAP_PAYLOAD_NOMEM;

  size_t dest_len = expected;
  size_t src_len = (size_t)maxhen_compressed_size - LZMA_CLI_HEADER_SIZE;
  const int res =
      LzmaUncompress(buf, &dest_len, maxhen_compressed + LZMA_CLI_HEADER_SIZE,
                     &src_len, maxhen_compressed, LZMA_PROPS_SIZE);
  if (res != 0 || dest_len != expected) {
    LOG_ERROR("LzmaUncompress failed: %d (got=%zu expected=%zu)", res,
              dest_len, expected);
    free(buf);
    return BOOTSTRAP_PAYLOAD_LZMA;
  }

  *out = buf;
  *out_size = dest_len;
  return BOOTSTRAP_PAYLOAD_OK;
}
