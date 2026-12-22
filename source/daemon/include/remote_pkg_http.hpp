/* Copyright (C) 2026 MaxHEN
 *
 * Lightweight HTTP server (:9080) for Remote PKG Upload/Install and Web UI
 * customization from any phone or PC browser on the local network.
 */
#pragma once

#include <cstdint>

namespace max::daemon::remote_pkg_http {

inline constexpr int kDefaultPort = 9080;

bool start() noexcept;
void quiesce_active_writers(uint32_t max_wait_ms = 1500) noexcept;
void stop() noexcept;

} // namespace max::daemon::remote_pkg_http
