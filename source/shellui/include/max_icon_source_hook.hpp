/* Copyright (C) 2025 MaxHEN / LightningMods */
#pragma once

struct MonoImage;

/*
 * ReactButton uses invertedIconSource while focused.  Asset-path icons only
 * populate iconSource, so mirror MaxHEN's source into both properties.
 * Shared by HomeUI top navigation and the Control Center extension host.
 */
void install_max_icon_source_hook(MonoImage *react_pui);
