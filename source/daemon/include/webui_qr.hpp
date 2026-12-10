/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Generates a scannable QR code PNG (/data/MaxHEN/webui_qr.png) for the
 * WebUI URL (http://<PS5_IP>:9080/) using miniz PNG encoding.
 */
#pragma once

#include <string>

namespace max::daemon::webui_qr {

bool generate_qr_png(const std::string &text, const std::string &out_path);

} // namespace max::daemon::webui_qr
