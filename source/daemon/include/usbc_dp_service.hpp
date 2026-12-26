#pragma once

#include <string>

namespace max::daemon::usbc_dp {

/**
 * Starts or stops the USB-C DisplayPort service to match `enabled`.
 * When disabled while currently routing over USB-C, restores HDMI output.
 */
void sync_settings(bool enabled);

/** Returns JSON describing current USB-C DisplayPort state, route, link, and error. */
std::string status_json();

/** Reads custom VID:PID adapter lines from /data/ps5-usbc-dp.conf (or MaxHEN fallback). */
std::string read_adapters_conf();

/** Validates and writes VID:PID adapter lines (up to 5 entries, <= 1024 bytes). */
bool save_adapters_conf(const std::string &text, std::string &out_err);

} // namespace max::daemon::usbc_dp
