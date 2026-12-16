/* Copyright (C) 2026 MaxHEN / LightningMods */

#include "bootstrap_assets.h"

#include <max/fs.h>
#include <max/notify.h>

#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

extern uint8_t sicon_start[];
extern const unsigned int sicon_size;
extern uint8_t hero_bg_start[];
extern const unsigned int hero_bg_size;
extern uint8_t hero_bg_sunset_start[];
extern const unsigned int hero_bg_sunset_size;
extern uint8_t hero_bg_aero_start[];
extern const unsigned int hero_bg_aero_size;
extern uint8_t hero_bg_aurora_start[];
extern const unsigned int hero_bg_aurora_size;

#define MAX_ICON(name)                                                       \
  extern uint8_t name##_start[];                                               \
  extern const unsigned int name##_size;
#include "icon_manifest.inc"
#undef MAX_ICON

typedef struct EmbeddedIcon {
  const char *name;
  const uint8_t *data;
  const unsigned int *size;
} EmbeddedIcon;

static const EmbeddedIcon kEmbeddedIcons[] = {
#define MAX_ICON(name) {#name, name##_start, &name##_size},
#include "icon_manifest.inc"
#undef MAX_ICON
};

bool bootstrap_assets_write(void) {
  mkdir("/data/MaxHEN", 0777);
  mkdir("/data/MaxHEN/assets", 0777);
  mkdir("/user/data", 0777);
  mkdir("/user/data/MaxHEN", 0777);

  const bool startup_icon_ready = write_file_atomic(
      MAX_NOTIFY_ICON_PATH, sicon_start, sicon_size);

  (void)write_file_atomic("/data/MaxHEN/assets/hero_bg_obsidian.png",
                          hero_bg_start, hero_bg_size);
  (void)write_file_atomic("/data/MaxHEN/assets/hero_bg_sunset.png",
                          hero_bg_sunset_start, hero_bg_sunset_size);
  (void)write_file_atomic("/data/MaxHEN/assets/hero_bg_aero.png",
                          hero_bg_aero_start, hero_bg_aero_size);
  (void)write_file_atomic("/data/MaxHEN/assets/hero_bg_aurora.png",
                          hero_bg_aurora_start, hero_bg_aurora_size);

  if (access("/user/data/MaxHEN/hero_bg.png", F_OK) != 0) {
    (void)write_file_atomic("/user/data/MaxHEN/hero_bg.png",
                            hero_bg_sunset_start, hero_bg_sunset_size);
  }

  for (size_t i = 0; i < sizeof(kEmbeddedIcons) / sizeof(kEmbeddedIcons[0]);
       ++i) {
    char path[256];
    snprintf(path, sizeof(path), "/data/MaxHEN/assets/%s.png",
             kEmbeddedIcons[i].name);
    (void)write_file_atomic(path, kEmbeddedIcons[i].data,
                            *kEmbeddedIcons[i].size);
  }

  mkdir("/system_ex/vsh_asset", 0777);
  (void)write_file_atomic("/system_ex/vsh_asset/maxhen.png", sicon_start,
                          sicon_size);
  (void)write_file_atomic("/system_ex/vsh_asset/maxhen_1.png", sicon_start,
                          sicon_size);
  return startup_icon_ready;
}
