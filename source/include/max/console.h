/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Console platform detection helpers (PS5 vs PS4 / Orbis).
 */
#pragma once

#if defined(__ORBIS__) || defined(PS4)
#define MAX_IS_PS4 1
#define MAX_IS_PS5 0
#define MAX_CONSOLE_NAME "PS4"
#else
#define MAX_IS_PS4 0
#define MAX_IS_PS5 1
#define MAX_CONSOLE_NAME "PS5"
#endif

#define MAX_DATA_DIR "/data/MaxHEN"
