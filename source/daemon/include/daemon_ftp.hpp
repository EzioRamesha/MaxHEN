/* Copyright (C) 2026 MaxHEN
 *
 * Built-in zero-copy FTP server (zftpd, MIT) controller on :2121.
 */
#pragma once

#include <cstdint>

namespace max::daemon::ftp {

bool start(uint16_t port = 2121, const char *root = "/") noexcept;
void stop() noexcept;
bool is_running() noexcept;

} // namespace max::daemon::ftp
