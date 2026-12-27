/* Copyright (C) 2026 MaxHEN / ps5-direct-transfer contributors
 *
 * Event-driven Direct Ethernet link maintainer (eth0 -> 10.55.0.2/30)
 * without touching Wi-Fi or the default route.
 */
#pragma once

#include <max/kqueue_reactor.hpp>
#include <string>

namespace max::daemon::direct_eth {

constexpr const char *kInterface = "eth0";
constexpr const char *kAddress = "10.55.0.2";
constexpr const char *kNetmask = "255.255.255.252";
constexpr const char *kBroadcast = "10.55.0.3";

/** Return true if eth0 is IFF_UP with IPv4 address 10.55.0.2. */
bool link_ok() noexcept;

/** Bring eth0 up and assign 10.55.0.2/30 without changing the default route. */
bool ensure_link_up() noexcept;

/** Return JSON status for WebUI: {"ok":true,"enabled":...,"up":...,"ip":"10.55.0.2","iface":"eth0"}. */
std::string status_json();

} // namespace max::daemon::direct_eth

void direct_eth_attach(max::lifecycle::KqueueReactor &reactor) noexcept;
void direct_eth_detach(max::lifecycle::KqueueReactor &reactor) noexcept;
void direct_eth_notify_config_changed() noexcept;
