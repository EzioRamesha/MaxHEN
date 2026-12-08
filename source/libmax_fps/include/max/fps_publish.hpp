/* Copyright (C) 2026 MaxHEN / LightningMods */
#pragma once

#include <max/fps_sample.h>

namespace max {
namespace fps {

bool publish_open();
void publish_close();
void publish(const OnionFpsSample &sample);

} // namespace fps
} // namespace max
