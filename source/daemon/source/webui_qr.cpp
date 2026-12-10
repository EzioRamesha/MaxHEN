/* Copyright (C) 2026 MaxHEN / Ezio/Ramesh
 *
 * Compact QR Version 3 (29x29, EC Level L, Byte mode, up to 53 bytes)
 * PNG generator using miniz's built-in PNG writer.
 */

#include "webui_qr.hpp"
#include "miniz.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace max::daemon::webui_qr {
namespace {

constexpr int kSize = 29;       // Version 3: 29x29 modules
constexpr int kDataBytes = 55;  // V3-L total data codewords
constexpr int kEcBytes = 15;    // V3-L EC codewords (1 block)

uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1)
      r ^= a;
    const bool hi = (a & 0x80) != 0;
    a <<= 1;
    if (hi)
      a ^= 0x1d;
    b >>= 1;
  }
  return r;
}

void rs_encode(const uint8_t *data, int data_len, uint8_t *ec_out, int ec_len) {
  std::vector<uint8_t> gen(ec_len + 1, 0);
  gen[0] = 1;
  uint8_t root = 1;
  for (int i = 0; i < ec_len; ++i) {
    for (int j = i + 1; j > 0; --j)
      gen[j] = gen[j - 1] ^ gf_mul(gen[j], root);
    gen[0] = gf_mul(gen[0], root);
    root = gf_mul(root, 2);
  }
  std::vector<uint8_t> rem(ec_len, 0);
  for (int i = 0; i < data_len; ++i) {
    const uint8_t factor = data[i] ^ rem[0];
    std::memmove(rem.data(), rem.data() + 1, ec_len - 1);
    rem[ec_len - 1] = 0;
    for (int j = 0; j < ec_len; ++j)
      rem[j] ^= gf_mul(gen[ec_len - 1 - j], factor);
  }
  std::memcpy(ec_out, rem.data(), ec_len);
}

struct QrMatrix {
  uint8_t mod[kSize][kSize]{};
  bool fn[kSize][kSize]{};

  void set_fn(int r, int c, bool dark) {
    if (r >= 0 && r < kSize && c >= 0 && c < kSize) {
      mod[r][c] = dark ? 1 : 0;
      fn[r][c] = true;
    }
  }

  void draw_finder(int r0, int c0) {
    for (int dr = -1; dr <= 7; ++dr) {
      for (int dc = -1; dc <= 7; ++dc) {
        const bool in = dr >= 0 && dr <= 6 && dc >= 0 && dc <= 6;
        const bool dark =
            in && (dr == 0 || dr == 6 || dc == 0 || dc == 6 ||
                   (dr >= 2 && dr <= 4 && dc >= 2 && dc <= 4));
        set_fn(r0 + dr, c0 + dc, dark);
      }
    }
  }

  void draw_align(int r0, int c0) {
    for (int dr = -2; dr <= 2; ++dr) {
      for (int dc = -2; dc <= 2; ++dc) {
        const bool dark =
            std::max(std::abs(dr), std::abs(dc)) != 1;
        set_fn(r0 + dr, c0 + dc, dark);
      }
    }
  }
};

void draw_format(QrMatrix &m, int mask) {
  uint32_t data = (1u << 3) | static_cast<uint32_t>(mask); // EC L = 01
  uint32_t rem = data << 10;
  for (int i = 14; i >= 10; --i) {
    if ((rem >> i) & 1u)
      rem ^= (0x537u << (i - 10));
  }
  const uint32_t bits = ((data << 10) | rem) ^ 0x5412u;
  for (int i = 0; i <= 5; ++i)
    m.set_fn(8, i, ((bits >> (14 - i)) & 1u) != 0);
  m.set_fn(8, 7, ((bits >> 8) & 1u) != 0);
  m.set_fn(8, 8, ((bits >> 7) & 1u) != 0);
  m.set_fn(7, 8, ((bits >> 6) & 1u) != 0);
  for (int i = 0; i <= 5; ++i)
    m.set_fn(5 - i, 8, ((bits >> (5 - i)) & 1u) != 0);
  for (int i = 0; i < 7; ++i)
    m.set_fn(kSize - 1 - i, 8, ((bits >> (14 - i)) & 1u) != 0);
  m.set_fn(kSize - 8, 8, true);
  for (int i = 0; i < 8; ++i)
    m.set_fn(8, kSize - 8 + i, ((bits >> (7 - i)) & 1u) != 0);
}

} // namespace

bool generate_qr_png(const std::string &text, const std::string &out_path) {
  if (text.empty() || text.size() > 53)
    return false;

  // Encode Byte mode (4-bit mode 0100 + 8-bit len + payload + terminator + pad).
  std::vector<uint8_t> cw(kDataBytes + kEcBytes, 0);
  int bit_pos = 0;
  auto push_bits = [&](uint32_t val, int n) {
    for (int i = n - 1; i >= 0; --i) {
      if ((val >> i) & 1u)
        cw[bit_pos / 8] |= static_cast<uint8_t>(1u << (7 - (bit_pos % 8)));
      ++bit_pos;
    }
  };
  push_bits(0x4, 4);
  push_bits(static_cast<uint32_t>(text.size()), 8);
  for (unsigned char ch : text)
    push_bits(ch, 8);
  push_bits(0, std::min(4, kDataBytes * 8 - bit_pos));
  while (bit_pos % 8 != 0)
    ++bit_pos;
  int byte_idx = bit_pos / 8;
  bool alt = false;
  while (byte_idx < kDataBytes) {
    cw[byte_idx++] = alt ? 0x11 : 0xEC;
    alt = !alt;
  }
  rs_encode(cw.data(), kDataBytes, cw.data() + kDataBytes, kEcBytes);

  QrMatrix m;
  m.draw_finder(0, 0);
  m.draw_finder(0, kSize - 7);
  m.draw_finder(kSize - 7, 0);
  m.draw_align(22, 22);
  for (int i = 8; i < kSize - 8; ++i) {
    m.set_fn(6, i, (i % 2) == 0);
    m.set_fn(i, 6, (i % 2) == 0);
  }
  draw_format(m, 0); // Mask 0: (r + c) % 2 == 0

  int total_bits = static_cast<int>(cw.size()) * 8;
  int bi = 0;
  bool up = true;
  for (int right = kSize - 1; right >= 1; right -= 2) {
    if (right == 6)
      right = 5;
    for (int step = 0; step < kSize; ++step) {
      const int r = up ? (kSize - 1 - step) : step;
      for (int dx = 0; dx < 2; ++dx) {
        const int c = right - dx;
        if (m.fn[r][c])
          continue;
        bool dark = false;
        if (bi < total_bits) {
          dark = ((cw[bi / 8] >> (7 - (bi % 8))) & 1u) != 0;
          ++bi;
        }
        if (((r + c) % 2) == 0)
          dark = !dark;
        m.mod[r][c] = dark ? 1 : 0;
      }
    }
    up = !up;
  }

  // Render at 4px per module with 2-module quiet zone -> (29 + 4) * 4 = 132x132 RGBA.
  constexpr int kScale = 4;
  constexpr int kQuiet = 2;
  constexpr int kImg = (kSize + 2 * kQuiet) * kScale;
  std::vector<uint8_t> rgba(kImg * kImg * 4, 255);
  for (int r = 0; r < kSize; ++r) {
    for (int c = 0; c < kSize; ++c) {
      if (!m.mod[r][c])
        continue;
      for (int y = 0; y < kScale; ++y) {
        for (int x = 0; x < kScale; ++x) {
          const int py = (r + kQuiet) * kScale + y;
          const int px = (c + kQuiet) * kScale + x;
          uint8_t *p = &rgba[(py * kImg + px) * 4];
          p[0] = 10;
          p[1] = 16;
          p[2] = 32;
          p[3] = 255;
        }
      }
    }
  }

  size_t png_len = 0;
  void *png = tdefl_write_image_to_png_file_in_memory(
      rgba.data(), kImg, kImg, 4, &png_len);
  if (!png || png_len == 0)
    return false;

  FILE *fp = std::fopen(out_path.c_str(), "wb");
  bool ok = false;
  if (fp) {
    ok = (std::fwrite(png, 1, png_len, fp) == png_len);
    std::fclose(fp);
  }
  mz_free(png);
  return ok;
}

} // namespace max::daemon::webui_qr
