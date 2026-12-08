#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cheats/cheat_engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Shared C helpers for C++ parsers + ShnExt. Keep small; no orchestration. */

int max_cheat_hex_decode(const char *hex, uint8_t *out, size_t max_len,
                           size_t *out_len);
/** Copy a UTF-8 string without splitting a code point at the output limit. */
size_t max_cheat_copy_utf8(char *out, size_t out_size, const char *value);
char *max_cheat_load_file_buffer(const char *path, long *size_out);
void max_cheat_replace_all(char *text, size_t cap, const char *from,
                             const char *to);
void max_cheat_xml_unescape(char *text);
void max_cheat_secure_zero(void *ptr, size_t len);

/** ShnExt (deflate + AES + cJSON + optional keystone). Adapter: ShnExtCheatParser. */
int max_cheat_parse_shnext_buffer(const char *data, size_t size,
                                    max_cheat_file_t *out);

#ifdef __cplusplus
}
#endif
