/* Copyright (C) 2026 MaxHEN / LightningMods
 *
 * Seqlock record published by the daemon FPS sampler and read by ShellUI.
 * Header-only: ShellUI must not link libmax_fps (no DMAP / ioctl).
 */
#pragma once

#include <max/system_tmp.h>

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_FPS_MAGIC 0x4F465053u /* 'OFPS' */
#define MAX_FPS_SAMPLE_BYTES 128
#define MAX_FPS_STALE_NS 2000000000ull /* 2 s */

enum MaxFpsSource {
  MAX_FPS_SRC_NONE = 0,
  MAX_FPS_SRC_SCANOUT = 1u << 0,
  MAX_FPS_SRC_RING = 1u << 1,
  MAX_FPS_SRC_GLOBAL = 1u << 2,
  MAX_FPS_SRC_HYBRID = 1u << 3,
  MAX_FPS_SRC_MULTIPASS = 1u << 4,
  MAX_FPS_SRC_BC = 1u << 5
};

struct MaxFpsSample {
  uint32_t magic;
  uint32_t seq;
  int32_t pid;
  uint8_t valid;
  uint8_t source;
  uint8_t pad[2];
  float fps;
  uint32_t pad_align;
  uint64_t unix_ns;
  char title_id[16];
  uint8_t reserved[80];
};

static inline uint64_t max_fps_realtime_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline int max_fps_seqlock_load(const volatile struct MaxFpsSample *src,
                                         struct MaxFpsSample *dst) {
  if (!src || !dst)
    return -1;
  for (int i = 0; i < 8; ++i) {
    const uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1u)
      continue;
    memcpy(dst, (const void *)src, sizeof(*dst));
    const uint32_t s2 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
    if (s1 == s2 && (s2 & 1u) == 0)
      return 0;
  }
  return -1;
}

static inline struct MaxFpsSample *max_fps_map_ro(void) {
  const int fd = open(MAX_SYSTEM_TMP_FPS_SAMPLE, O_RDONLY);
  if (fd < 0)
    return (struct MaxFpsSample *)MAP_FAILED;
  struct stat st;
  if (fstat(fd, &st) != 0 || st.st_size < (off_t)MAX_FPS_SAMPLE_BYTES) {
    close(fd);
    return (struct MaxFpsSample *)MAP_FAILED;
  }
  void *p = mmap(NULL, MAX_FPS_SAMPLE_BYTES, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  return (struct MaxFpsSample *)p;
}

static inline int max_fps_read(struct MaxFpsSample *out) {
  static struct MaxFpsSample *map = NULL;
  if (!out)
    return -1;
  memset(out, 0, sizeof(*out));
  struct MaxFpsSample *cur = __atomic_load_n(&map, __ATOMIC_ACQUIRE);
  if (cur == NULL || cur == (struct MaxFpsSample *)MAP_FAILED) {
    struct MaxFpsSample *mapped = max_fps_map_ro();
    if (mapped == (struct MaxFpsSample *)MAP_FAILED) {
      return -1;
    }
    struct MaxFpsSample *expected = cur;
    if (__atomic_compare_exchange_n(&map, &expected, mapped, 0,
                                    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
      cur = mapped;
    } else {
      munmap(mapped, MAX_FPS_SAMPLE_BYTES);
      cur = expected;
      if (cur == NULL || cur == (struct MaxFpsSample *)MAP_FAILED)
        return -1;
    }
  }
  struct MaxFpsSample local;
  if (max_fps_seqlock_load(cur, &local) != 0)
    return -1;
  if (local.magic != MAX_FPS_MAGIC || !local.valid)
    return -1;
  const uint64_t now = max_fps_realtime_ns();
  if (local.unix_ns == 0 || now < local.unix_ns ||
      now - local.unix_ns > MAX_FPS_STALE_NS)
    return -1;
  *out = local;
  return 0;
}

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
static_assert(sizeof(MaxFpsSample) == MAX_FPS_SAMPLE_BYTES,
              "MaxFpsSample must stay 128 bytes");
static_assert(offsetof(MaxFpsSample, unix_ns) == 24,
              "unix_ns must be 8-byte aligned");
#endif
