/* Copyright (C) 2026 MaxHEN
 *
 * Lock-free mmap'd ShellUI render heartbeat for silent freeze detection.
 * Header-only so ShellUI and daemon share it with zero extra link deps.
 */
#pragma once

#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_FREEZE_HB_MAGIC 0x4D584842u /* 'MXHB' */
#define MAX_FREEZE_HB_PATH "/user/data/MaxHEN/tmp/shellui_hb"
#define MAX_FREEZE_HB_BYTES 64

struct MaxFreezeHb {
  uint32_t magic;
  uint32_t seq;
  uint64_t mono_ns;
  uint8_t reserved[48];
};

static inline uint64_t max_freeze_mono_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline void max_freeze_hb_touch(void) {
  static volatile struct MaxFreezeHb *s_map = NULL;
  static uint64_t s_last_ns = 0;
  const uint64_t now = max_freeze_mono_ns();
  if (now == 0)
    return;
  if (s_last_ns != 0 && (now - s_last_ns) < 250000000ull)
    return;
  s_last_ns = now;

  if (!s_map) {
    (void)mkdir("/user/data/MaxHEN", 0777);
    (void)mkdir("/user/data/MaxHEN/tmp", 0777);
    const int fd = open(MAX_FREEZE_HB_PATH, O_RDWR | O_CREAT, 0644);
    if (fd < 0)
      return;
    if (ftruncate(fd, MAX_FREEZE_HB_BYTES) != 0) {
      close(fd);
      return;
    }
    void *p = mmap(NULL, MAX_FREEZE_HB_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd, 0);
    close(fd);
    if (p == MAP_FAILED)
      return;
    s_map = (volatile struct MaxFreezeHb *)p;
    s_map->magic = MAX_FREEZE_HB_MAGIC;
  }

  const uint32_t next_seq = __atomic_load_n(&s_map->seq, __ATOMIC_RELAXED) + 1u;
  __atomic_store_n(&s_map->mono_ns, now, __ATOMIC_RELEASE);
  __atomic_store_n(&s_map->seq, next_seq, __ATOMIC_RELEASE);
}

static inline int max_freeze_hb_read(uint64_t *out_mono_ns, uint32_t *out_seq) {
  static const volatile struct MaxFreezeHb *s_rmap = NULL;
  if (!s_rmap) {
    const int fd = open(MAX_FREEZE_HB_PATH, O_RDONLY);
    if (fd < 0)
      return -1;
    void *p = mmap(NULL, MAX_FREEZE_HB_BYTES, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
      return -1;
    s_rmap = (const volatile struct MaxFreezeHb *)p;
  }
  if (__atomic_load_n(&s_rmap->magic, __ATOMIC_ACQUIRE) != MAX_FREEZE_HB_MAGIC)
    return -1;
  if (out_mono_ns)
    *out_mono_ns = __atomic_load_n(&s_rmap->mono_ns, __ATOMIC_ACQUIRE);
  if (out_seq)
    *out_seq = __atomic_load_n(&s_rmap->seq, __ATOMIC_ACQUIRE);
  return 0;
}

#ifdef __cplusplus
}
#endif
