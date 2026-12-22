#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::ps5_pkg {

/// Encode an RGBA8888 pixel buffer into a DX10 BC7-UNORM (format 98) DDS file.
bool encode_rgba_to_dds(const uint8_t *rgba, uint32_t width, uint32_t height,
                        std::vector<uint8_t> &out_dds);

/// Decode an 8-bit PNG (Gray, RGB, Indexed, Gray+Alpha, or RGBA) to RGBA8888.
bool decode_png_to_rgba(const uint8_t *png, size_t png_len,
                        std::vector<uint8_t> &out_rgba, uint32_t &out_w,
                        uint32_t &out_h, std::string &err);

/// Convert a PNG byte buffer into a DX10 BC7-UNORM DDS byte buffer.
bool encode_png_to_dds(const uint8_t *png, size_t png_len,
                       std::vector<uint8_t> &out_dds, std::string &err);

} // namespace max::daemon::ps5_pkg
