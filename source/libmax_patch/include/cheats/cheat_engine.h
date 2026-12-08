#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <max/target_module_info.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Patch byte cap (fixed arrays in max_patch_t). Cheat/patch counts are dynamic. */
#ifndef MAX_MAX_PATCH_BYTES
#define MAX_MAX_PATCH_BYTES 1024
#endif

/* File-level credit authors (GoldHEN credits / SHN Moder / ShnExt author). */
#ifndef MAX_MAX_AUTHORS
#define MAX_MAX_AUTHORS 16
#endif
#ifndef MAX_AUTHOR_NAME_LEN
#define MAX_AUTHOR_NAME_LEN 64
#endif

#ifndef MAX_MAX_PATTERN_BYTES
#define MAX_MAX_PATTERN_BYTES 255
#endif

/* Section bounds (matches util_module_info_t) */
#ifndef MODULE_INFO_MAX_SECTIONS
#define MODULE_INFO_MAX_SECTIONS UTIL_MODULE_INFO_MAX_SECTIONS
#endif

typedef enum {
  MAX_PATCH_DIRECT = 0,
  MAX_PATCH_MASK = 1,
  MAX_PATCH_MASK_JUMP32 = 2
} max_patch_kind_t;

typedef struct {
  /* Zero preserves the fixed-address behavior of existing parser formats. */
  max_patch_kind_t kind;
  bool code_cave_reloc;
  bool absolute;
  bool is_asm; /* ShnExt may leave unassembled ASM text */
  bool restore_original; /* Disable by restoring bytes captured before enable. */
  int section;
  uint64_t offset;
  size_t on_len;
  size_t off_len;
  uint8_t on[MAX_MAX_PATCH_BYTES];
  uint8_t off[MAX_MAX_PATCH_BYTES];
  uint16_t pattern_len;
  int64_t pattern_offset;
  uint8_t pattern[MAX_MAX_PATTERN_BYTES];
  uint8_t pattern_mask[MAX_MAX_PATTERN_BYTES];
  uint16_t target_len;
  uint8_t target[MAX_MAX_PATTERN_BYTES];
  uint16_t jump_size;
} max_patch_t;

typedef struct {
  char name[256];
  char description[256];
  char module_name[128];
  bool enabled;
  size_t patch_count;
  size_t patch_capacity;
  max_patch_t *patches;
} max_cheat_entry_t;

typedef struct {
  char name[256];
  char process[128];
  size_t author_count;
  char authors[MAX_MAX_AUTHORS][MAX_AUTHOR_NAME_LEN];
  size_t cheat_count;
  size_t cheat_capacity;
  int master_code_id;
  pid_t last_applied_pid;
  max_cheat_entry_t *cheats;
} max_cheat_file_t;

size_t max_cheat_copy_utf8(char *out, size_t out_size, const char *value);
void max_cheat_secure_zero(void *ptr, size_t len);
void max_cheat_file_clear(max_cheat_file_t *f);
/** Append unique non-empty author; returns 0 on success/duplicate, -1 if full/invalid. */
int max_cheat_file_add_author(max_cheat_file_t *f, const char *author);
int max_cheat_file_ensure_cheat(max_cheat_file_t *f);
int max_cheat_entry_ensure_patch(max_cheat_entry_t *e);

#ifdef __cplusplus
}
#endif
