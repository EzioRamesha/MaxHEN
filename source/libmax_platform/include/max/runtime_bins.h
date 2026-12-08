/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Staged runtime ELF store (/data/MaxHEN/bin) + boot-authoritative manifest
 * (/system_tmp/maxhen/runtime_bins.manifest).
 *
 * Bootstrapper embeds each runtime ELF once, stages unchanged-skipping copies
 * to /data/MaxHEN/bin, and publishes their SHA-1 + byte size manifest under
 * /system_tmp. Daemon then launches util via private :9020 `file:` URI and
 * loads shellui/max_elfldr on demand without keeping 14.5 MB of duplicate
 * .incbin blobs wired in RAM.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MAX_RUNTIME_BIN_DIR
#if defined(MAX_HOST_TEST) && defined(MAX_DATA_ROOT)
#define MAX_RUNTIME_BIN_DIR MAX_DATA_ROOT "/bin"
#else
#define MAX_RUNTIME_BIN_DIR "/data/MaxHEN/bin"
#endif
#endif

#define MAX_RUNTIME_BIN_ELFLDR "max_elfldr.elf"
#define MAX_RUNTIME_BIN_UTIL "util.elf"
#define MAX_RUNTIME_BIN_DAEMON "daemon.elf"
#define MAX_RUNTIME_BIN_SHELLUI "shellui.elf"

typedef struct max_runtime_bin_spec {
  const char *name;
  const uint8_t *data;
  size_t size;
} max_runtime_bin_spec_t;

/**
 * Stage embedded ELF binaries into `bin_dir` (skipping writes when size + SHA-1
 * already match on disk) and publish an atomic manifest at `manifest_path`.
 */
bool max_runtime_bins_stage_ex(const char *bin_dir, const char *manifest_path,
                                 const max_runtime_bin_spec_t *specs,
                                 size_t count, size_t *written_count_out);

bool max_runtime_bins_stage(const max_runtime_bin_spec_t *specs,
                              size_t count, size_t *written_count_out);

/**
 * Verify that `<bin_dir>/<name>` matches the size, ELF magic, and SHA-1 digest
 * recorded in `manifest_path`, writing its absolute path to `resolved_path_out`.
 */
bool max_runtime_bin_verify_ex(const char *bin_dir, const char *manifest_path,
                                 const char *name, char *resolved_path_out,
                                 size_t resolved_path_size);

bool max_runtime_bin_verify(const char *name, char *resolved_path_out,
                              size_t resolved_path_size);

/**
 * Load `<bin_dir>/<name>` into a newly malloc'd buffer after verifying its size,
 * ELF magic, and SHA-1 digest against `manifest_path`. Caller owns `*buf_out`.
 */
bool max_runtime_bin_load_ex(const char *bin_dir, const char *manifest_path,
                               const char *name, uint8_t **buf_out,
                               size_t *size_out);

bool max_runtime_bin_load(const char *name, uint8_t **buf_out,
                            size_t *size_out);

#ifdef __cplusplus
}
#endif
