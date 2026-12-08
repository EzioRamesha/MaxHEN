#pragma once

namespace max::daemon::headset {

bool start() noexcept;
void stop() noexcept;
bool is_vr_active() noexcept;

} // namespace max::daemon::headset
