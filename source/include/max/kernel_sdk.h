/* Copyright (C) 2025 MaxHEN / LightningMods
 *
 * Unified kernel SDK header for PS5 (ps5-payload-sdk) and PS4 (ps4-payload-sdk).
 */
#pragma once

#if defined(__ORBIS__) || defined(PS4)
#include <ps4/kernel.h>
#else
#include <ps5/kernel.h>
#endif
