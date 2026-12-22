// SPDX-License-Identifier: GPL-3.0-or-later
#include "platform/ps5/request_template.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint64_t request_u64(const unsigned char *bytes) {
  uint64_t value = 0;
  memcpy(&value, bytes, sizeof value);
  return value;
}

static uint32_t request_u32(const unsigned char *bytes) {
  uint32_t value = 0;
  memcpy(&value, bytes, sizeof value);
  return value;
}

int pbs_ps5_native_request_matches(
    const unsigned char *request, size_t length,
    const pbs_ps5_offset_profile *profile) {
  if (!request || !profile || length < profile->avcap2.request_size)
    return 0;
  const pbs_ps5_avcap2_offsets *avcap = &profile->avcap2;
  const pbs_ps5_remoteplay_offsets *rp = &profile->remoteplay;
  if (avcap->request_size < 0x80 || avcap->request_size > 0x400 ||
      rp->rate.offset + 16 > avcap->request_size ||
      rp->image.offset + 16 > avcap->request_size ||
      rp->paste_offset + 8 > avcap->request_size ||
      rp->mask_mode_offset + 4 > avcap->request_size)
    return 0;
  return request_u64(request) == avcap->request_size &&
         request_u64(request + 8) == 0x28 &&
         request_u64(request + rp->rate.offset) == rp->rate.size &&
         request_u64(request + rp->rate.offset + 8) ==
             rp->rate.descriptor_size &&
         request_u64(request + rp->image.offset) == rp->image.size &&
         request_u64(request + rp->image.offset + 8) ==
             rp->image.descriptor_size &&
         request_u64(request + rp->paste_offset) == 0x88 &&
         request_u32(request + rp->mask_mode_offset) == 2;
}

int pbs_ps5_native_request_matches_expected(
    const unsigned char *request, size_t length,
    const pbs_ps5_offset_profile *profile,
    uint32_t width, uint32_t height, uint32_t feature,
    uint32_t usage, uint32_t resolution, uint32_t fps_mode) {
  if (!pbs_ps5_native_request_matches(request, length, profile)) return 0;
  const pbs_ps5_remoteplay_offsets *rp = &profile->remoteplay;
  return request_u32(request + rp->width_offset) == width &&
         request_u32(request + rp->height_offset) == height &&
         request_u32(request + 0x28) == feature &&
         request_u32(request + 0x14) == usage &&
         request_u32(request + 0x18) == resolution &&
         request_u32(request + 0x1c) == fps_mode;
}

int pbs_ps5_native_request_has_descriptors(
    const unsigned char *request, size_t length,
    const pbs_ps5_offset_profile *profile) {
  if (!request || !profile) return 0;
  const pbs_ps5_avcap2_offsets *avcap = &profile->avcap2;
  size_t kind = avcap->kind_offset;
  /* The furthest slot (kind+0x40) plus its 8-byte pointer must fit. */
  if (kind + 0x48 > avcap->request_size || avcap->request_size > length)
    return 0;
  if (request_u32(request + kind) != 1) return 0;
  static const size_t slot[] = {0x18, 0x20, 0x38, 0x40};
  for (size_t i = 0; i < sizeof slot / sizeof slot[0]; ++i)
    if (request_u64(request + kind + slot[i]) == 0) return 0;
  return 1;
}

static int initializer_covers(const pbs_ps5_remoteplay_offsets *rp,
                              size_t offset) {
  if (!rp || !rp->initializers) return 0;
  for (uint16_t i = 0; i < rp->initializer_count; ++i) {
    const pbs_ps5_request_initializer *item = &rp->initializers[i];
    if (offset >= item->offset && offset - item->offset < item->size) return 1;
  }
  return 0;
}

static int runtime_covers(const pbs_ps5_remoteplay_offsets *rp,
                          size_t offset) {
  static const struct { size_t offset, size; } common[] = {
      {0x14, 4}, {0x18, 4}, {0x1c, 4}, {0x28, 4}};
  for (size_t i = 0; i < sizeof common / sizeof common[0]; ++i)
    if (offset >= common[i].offset &&
        offset - common[i].offset < common[i].size) return 1;
  const struct { size_t offset, size; } fields[] = {
      {rp->rate.offset + 0x10, 0x14},
      {rp->width_offset, 4}, {rp->height_offset, 4},
      {rp->video_mode_offset, 4}};
  for (size_t i = 0; i < sizeof fields / sizeof fields[0]; ++i)
    if (offset >= fields[i].offset && offset - fields[i].offset < fields[i].size)
      return 1;
  return 0;
}

void pbs_ps5_dump_native_request_diff(
    FILE *report, const unsigned char *built, const unsigned char *native,
    size_t length, const pbs_ps5_offset_profile *profile) {
  if (!report || !built || !native || !profile ||
      length != profile->avcap2.request_size || length > 0x400) return;
  size_t different = 0, initializer = 0, runtime = 0, residual = 0;
  for (size_t i = 0; i < length; ++i) {
    if (built[i] == native[i]) continue;
    ++different;
    if (initializer_covers(&profile->remoteplay, i)) ++initializer;
    else if (runtime_covers(&profile->remoteplay, i)) ++runtime;
    else ++residual;
  }
  fprintf(report,
          "Native request diff: bytes=%zu initializer=%zu runtime=%zu residual=%zu\n",
          different, initializer, runtime, residual);
  unsigned emitted = 0;
  for (size_t begin = 0; begin < length && emitted < 64;) {
    while (begin < length && built[begin] == native[begin]) ++begin;
    if (begin == length) break;
    size_t end = begin + 1;
    while (end < length && built[end] != native[end] && end - begin < 16) ++end;
    const char *kind = initializer_covers(&profile->remoteplay, begin)
                           ? "initializer"
                           : runtime_covers(&profile->remoteplay, begin)
                                 ? "runtime" : "residual";
    fprintf(report, "Native request diff +0x%03zx..0x%03zx %s built=",
            begin, end - 1, kind);
    for (size_t i = begin; i < end; ++i) fprintf(report, "%02x", built[i]);
    fputs(" native=", report);
    for (size_t i = begin; i < end; ++i) fprintf(report, "%02x", native[i]);
    fputc('\n', report);
    begin = end;
    ++emitted;
  }
  if (emitted == 64) fprintf(report, "Native request diff: output truncated\n");
}

#ifndef PBS_TEST
#include <ps5/kernel.h>
#include <ps5/mdbg.h>
#include <sys/sysctl.h>
#include <sys/user.h>

#define PBS_TEMPLATE_VMMAP_MAX (4u * 1024u * 1024u)
#define PBS_TEMPLATE_CHUNK (64u * 1024u)
#define PBS_TEMPLATE_SCAN_MAX (128u * 1024u * 1024u)

static int request_read(pid_t pid, intptr_t address, void *buffer, size_t size) {
  if (!mdbg_copyout(pid, address, buffer, size)) return 0;
  return kernel_proc_copyout(pid, address, buffer, size);
}

int pbs_ps5_find_native_request(
    pid_t pid, const pbs_ps5_offset_profile *profile,
    uint32_t width, uint32_t height, uint32_t feature,
    uint32_t usage, uint32_t resolution, uint32_t fps_mode,
    unsigned char *request, size_t capacity, FILE *report) {
  if (!profile || !request || capacity < profile->avcap2.request_size)
    return -1;
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_VMMAP, (int)pid};
  size_t map_size = 0;
  if (sysctl(mib, 4, NULL, &map_size, NULL, 0) || !map_size ||
      map_size > PBS_TEMPLATE_VMMAP_MAX) {
    if (report) fprintf(report, "Native request template: VM map unavailable\n");
    return -1;
  }
  size_t map_capacity = map_size + 16384;
  unsigned char *map = malloc(map_capacity);
  unsigned char *chunk = malloc(PBS_TEMPLATE_CHUNK);
  if (!map || !chunk || sysctl(mib, 4, map, &map_capacity, NULL, 0)) {
    free(chunk);
    free(map);
    if (report) fprintf(report, "Native request template: VM map read failed\n");
    return -1;
  }
  map_size = map_capacity;
  const size_t request_size = profile->avcap2.request_size;
  size_t scanned = 0;
  unsigned structural_candidates = 0;
  unsigned candidates = 0;
  int ambiguous = 0;
  uint32_t first_width = 0, first_height = 0, first_feature = 0;
  uint32_t first_usage = 0, first_resolution = 0, first_fps = 0;
  const unsigned char *cursor = map;
  const unsigned char *map_end = map + map_size;
  while ((size_t)(map_end - cursor) >= sizeof(int) &&
         scanned < PBS_TEMPLATE_SCAN_MAX) {
    int record_size = 0;
    memcpy(&record_size, cursor, sizeof record_size);
    if (record_size < (int)(offsetof(struct kinfo_vmentry, kve_path) + 1) ||
        (size_t)record_size > (size_t)(map_end - cursor)) break;
    uint64_t start = 0, finish = 0;
    int protection = 0;
    memcpy(&start, cursor + offsetof(struct kinfo_vmentry, kve_start), sizeof start);
    memcpy(&finish, cursor + offsetof(struct kinfo_vmentry, kve_end), sizeof finish);
    memcpy(&protection,
           cursor + offsetof(struct kinfo_vmentry, kve_protection),
           sizeof protection);
    cursor += record_size;
    if ((protection & 3) != 3 || (protection & 4) || finish <= start ||
        start > INTPTR_MAX || finish > INTPTR_MAX) continue;
    uint64_t position = start;
    while (position < finish && scanned < PBS_TEMPLATE_SCAN_MAX) {
      size_t length = finish - position < PBS_TEMPLATE_CHUNK
                          ? (size_t)(finish - position)
                          : PBS_TEMPLATE_CHUNK;
      if (length < request_size) break;
      if (request_read(pid, (intptr_t)position, chunk, length)) {
        position += length;
        scanned += length;
        continue;
      }
      for (size_t offset = 0; offset + request_size <= length; offset += 8) {
        if (!pbs_ps5_native_request_matches(chunk + offset, request_size,
                                            profile))
          continue;
        ++structural_candidates;
        if (structural_candidates == 1) {
          first_width = request_u32(chunk + offset + profile->remoteplay.width_offset);
          first_height = request_u32(chunk + offset + profile->remoteplay.height_offset);
          first_feature = request_u32(chunk + offset + 0x28);
          first_usage = request_u32(chunk + offset + 0x14);
          first_resolution = request_u32(chunk + offset + 0x18);
          first_fps = request_u32(chunk + offset + 0x1c);
        }
        if (!pbs_ps5_native_request_matches_expected(
                chunk + offset, request_size, profile,
                width, height, feature, usage, resolution, fps_mode))
          continue;
        ++candidates;
        if (candidates == 1)
          memcpy(request, chunk + offset, request_size);
        else if (memcmp(request, chunk + offset, request_size))
          ambiguous = 1;
      }
      scanned += length;
      if (length == PBS_TEMPLATE_CHUNK && length > request_size)
        position += length - request_size + 8;
      else
        position += length;
    }
  }
  free(chunk);
  free(map);
  if (report)
    fprintf(report,
            "Native request template: scanned=%zu structural=%u matched=%u ambiguous=%d first=%ux%u feature=%u usage=%u resolution=%u fps=%u requested=%ux%u/%u/%u/%u/%u\n",
            scanned, structural_candidates, candidates, ambiguous,
            first_width, first_height, first_feature, first_usage,
            first_resolution, first_fps, width, height, feature, usage,
            resolution, fps_mode);
  return candidates && !ambiguous ? 0 : -1;
}
#endif
