#include "ps5_dds_encoder.hpp"

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace max::daemon::ps5_pkg {
namespace {

constexpr uint32_t kDdsHeaderSize = 148u;
constexpr uint32_t kDxgiFormatBc7Unorm = 98u;
constexpr uint32_t kMaxImageDim = 4096u;

constexpr int kWeights4[16] = {
    0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64,
};

inline uint32_t rd_be32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

inline void wr_le32(uint8_t *dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>(v & 0xFFu);
  dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void write_dds_header(uint8_t *dst, uint32_t width, uint32_t height,
                      uint32_t linear_size) {
  std::memset(dst, 0, kDdsHeaderSize);
  dst[0] = 'D';
  dst[1] = 'D';
  dst[2] = 'S';
  dst[3] = ' ';
  wr_le32(dst + 4, 124u);
  wr_le32(dst + 8, 659463u); // DDSD_CAPS|HEIGHT|WIDTH|PIXELFORMAT|MIPMAPCOUNT|LINEARSIZE
  wr_le32(dst + 12, height);
  wr_le32(dst + 16, width);
  wr_le32(dst + 20, linear_size);
  wr_le32(dst + 28, 1u); // mipMapCount
  wr_le32(dst + 76, 32u);
  wr_le32(dst + 80, 4u); // DDPF_FOURCC
  dst[84] = 'D';
  dst[85] = 'X';
  dst[86] = '1';
  dst[87] = '0';
  wr_le32(dst + 108, 4096u); // DDSCAPS_TEXTURE
  wr_le32(dst + 128, kDxgiFormatBc7Unorm);
  wr_le32(dst + 132, 3u); // D3D10_RESOURCE_DIMENSION_TEXTURE2D
  wr_le32(dst + 140, 1u); // arraySize
}

void gather_block(const uint8_t *rgba, uint32_t width, uint32_t height,
                  uint32_t x0, uint32_t y0, uint8_t block[64]) {
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t y = std::min(y0 + i, height - 1u);
    for (uint32_t j = 0; j < 4; ++j) {
      const uint32_t x = std::min(x0 + j, width - 1u);
      const size_t src_off = (static_cast<size_t>(y) * width + x) * 4u;
      const size_t dst_off = (static_cast<size_t>(i) * 4u + j) * 4u;
      block[dst_off] = rgba[src_off];
      block[dst_off + 1] = rgba[src_off + 1];
      block[dst_off + 2] = rgba[src_off + 2];
      block[dst_off + 3] = rgba[src_off + 3];
    }
  }
}

void quantize_endpoint(const int v[4], int best[4], int &best_p, int recon[4]) {
  best_p = 0;
  int64_t best_err = std::numeric_limits<int64_t>::max();
  for (int p = 0; p <= 1; ++p) {
    int64_t err = 0;
    int cand[4]{};
    int rec[4]{};
    for (int j = 0; j < 4; ++j) {
      int q = (v[j] - p + 1) >> 1;
      q = std::clamp(q, 0, 127);
      const int r = (q << 1) | p;
      const int d = r - v[j];
      err += static_cast<int64_t>(d) * d;
      cand[j] = q;
      rec[j] = r;
    }
    if (err < best_err) {
      best_err = err;
      best_p = p;
      for (int j = 0; j < 4; ++j) {
        best[j] = cand[j];
        recon[j] = rec[j];
      }
    }
  }
}

int best_index(const int e0[4], const int e1[4], const uint8_t block[64],
               size_t po) {
  int result = 0;
  int64_t best_err = std::numeric_limits<int64_t>::max();
  for (int i = 0; i < 16; ++i) {
    const int w = kWeights4[i];
    int64_t err = 0;
    for (int j = 0; j < 4; ++j) {
      const int interp = (e0[j] * (64 - w) + e1[j] * w + 32) >> 6;
      const int d = interp - static_cast<int>(block[po + j]);
      err += static_cast<int64_t>(d) * d;
    }
    if (err < best_err) {
      best_err = err;
      result = i;
    }
  }
  return result;
}

inline void put_bits(uint64_t &lo, uint64_t &hi, int &pos, uint32_t value,
                     int count) {
  for (int i = 0; i < count; ++i) {
    if (((value >> i) & 1u) != 0u) {
      const int bit = pos + i;
      if (bit < 64)
        lo |= (1ULL << bit);
      else
        hi |= (1ULL << (bit - 64));
    }
  }
  pos += count;
}

void encode_block_mode6(const uint8_t block[64], uint8_t *dst) {
  int mn[4] = {255, 255, 255, 255};
  int mx[4] = {0, 0, 0, 0};
  for (int i = 0; i < 16; ++i) {
    for (int j = 0; j < 4; ++j) {
      const int v = block[i * 4 + j];
      if (v < mn[j])
        mn[j] = v;
      if (v > mx[j])
        mx[j] = v;
    }
  }
  int best0[4]{}, recon0[4]{}, p0 = 0;
  int best1[4]{}, recon1[4]{}, p1 = 0;
  quantize_endpoint(mn, best0, p0, recon0);
  quantize_endpoint(mx, best1, p1, recon1);

  int idx[16]{};
  for (int k = 0; k < 16; ++k)
    idx[k] = best_index(recon0, recon1, block, static_cast<size_t>(k) * 4u);

  if (idx[0] >= 8) {
    for (int j = 0; j < 4; ++j)
      std::swap(best0[j], best1[j]);
    std::swap(p0, p1);
    for (int k = 0; k < 16; ++k)
      idx[k] = 15 - idx[k];
  }

  uint64_t lo = 0, hi = 0;
  int pos = 0;
  put_bits(lo, hi, pos, 64u, 7); // Mode 6 (bit 6 set)
  for (int j = 0; j < 4; ++j) {
    put_bits(lo, hi, pos, static_cast<uint32_t>(best0[j]), 7);
    put_bits(lo, hi, pos, static_cast<uint32_t>(best1[j]), 7);
  }
  put_bits(lo, hi, pos, static_cast<uint32_t>(p0), 1);
  put_bits(lo, hi, pos, static_cast<uint32_t>(p1), 1);
  put_bits(lo, hi, pos, static_cast<uint32_t>(idx[0]), 3);
  for (int k = 1; k < 16; ++k)
    put_bits(lo, hi, pos, static_cast<uint32_t>(idx[k]), 4);

  for (int n = 0; n < 8; ++n)
    dst[n] = static_cast<uint8_t>((lo >> (n * 8)) & 0xFFu);
  for (int n = 0; n < 8; ++n)
    dst[8 + n] = static_cast<uint8_t>((hi >> (n * 8)) & 0xFFu);
}

inline uint8_t paeth_predictor(int a, int b, int c) {
  const int p = a + b - c;
  const int pa = std::abs(p - a);
  const int pb = std::abs(p - b);
  const int pc = std::abs(p - c);
  if (pa <= pb && pa <= pc)
    return static_cast<uint8_t>(a);
  if (pb <= pc)
    return static_cast<uint8_t>(b);
  return static_cast<uint8_t>(c);
}

} // namespace

bool encode_rgba_to_dds(const uint8_t *rgba, uint32_t width, uint32_t height,
                        std::vector<uint8_t> &out_dds) {
  out_dds.clear();
  if (!rgba || width == 0 || height == 0 || width > kMaxImageDim ||
      height > kMaxImageDim) {
    return false;
  }
  const uint64_t bx = (width + 3u) / 4u;
  const uint64_t by = (height + 3u) / 4u;
  const uint64_t linear_size = bx * by * 16ULL;
  if (linear_size > 64ULL * 1024 * 1024)
    return false;

  out_dds.resize(kDdsHeaderSize + static_cast<size_t>(linear_size));
  write_dds_header(out_dds.data(), width, height,
                   static_cast<uint32_t>(linear_size));

  uint8_t block[64]{};
  size_t off = kDdsHeaderSize;
  for (uint32_t y = 0; y < height; y += 4u) {
    for (uint32_t x = 0; x < width; x += 4u) {
      gather_block(rgba, width, height, x, y, block);
      encode_block_mode6(block, out_dds.data() + off);
      off += 16u;
    }
  }
  return true;
}

bool decode_png_to_rgba(const uint8_t *png, size_t png_len,
                        std::vector<uint8_t> &out_rgba, uint32_t &out_w,
                        uint32_t &out_h, std::string &err) {
  out_rgba.clear();
  out_w = 0;
  out_h = 0;
  static constexpr uint8_t kSig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  if (!png || png_len < 33 || std::memcmp(png, kSig, 8) != 0) {
    err = "Invalid PNG signature";
    return false;
  }

  bool got_ihdr = false;
  uint32_t w = 0, h = 0;
  uint8_t bit_depth = 0, color_type = 0, comp = 0, filt = 0, interlace = 0;
  std::vector<uint8_t> plte;
  std::vector<uint8_t> trns;
  std::vector<uint8_t> idat;

  size_t pos = 8;
  while (pos + 12 <= png_len) {
    const uint32_t clen = rd_be32(png + pos);
    const uint8_t *ctype = png + pos + 4;
    if (clen > png_len - (pos + 12)) {
      err = "Truncated PNG chunk";
      return false;
    }
    const uint8_t *cdata = png + pos + 8;
    if (std::memcmp(ctype, "IHDR", 4) == 0) {
      if (clen != 13) {
        err = "Invalid PNG IHDR";
        return false;
      }
      w = rd_be32(cdata);
      h = rd_be32(cdata + 4);
      bit_depth = cdata[8];
      color_type = cdata[9];
      comp = cdata[10];
      filt = cdata[11];
      interlace = cdata[12];
      got_ihdr = true;
    } else if (std::memcmp(ctype, "PLTE", 4) == 0) {
      plte.assign(cdata, cdata + clen);
    } else if (std::memcmp(ctype, "tRNS", 4) == 0) {
      trns.assign(cdata, cdata + clen);
    } else if (std::memcmp(ctype, "IDAT", 4) == 0) {
      if (idat.size() + clen > 32u * 1024u * 1024u) {
        err = "PNG IDAT too large";
        return false;
      }
      idat.insert(idat.end(), cdata, cdata + clen);
    } else if (std::memcmp(ctype, "IEND", 4) == 0) {
      break;
    }
    pos += 12u + clen;
  }

  if (!got_ihdr || w == 0 || h == 0 || w > kMaxImageDim || h > kMaxImageDim ||
      bit_depth != 8 || comp != 0 || filt != 0 || interlace != 0) {
    err = "Unsupported PNG format (requires non-interlaced 8-bit PNG)";
    return false;
  }

  uint32_t bpp = 0;
  switch (color_type) {
  case 0: bpp = 1; break; // Gray
  case 2: bpp = 3; break; // RGB
  case 3: bpp = 1; break; // Indexed
  case 4: bpp = 2; break; // Gray+Alpha
  case 6: bpp = 4; break; // RGBA
  default:
    err = "Unsupported PNG color type";
    return false;
  }
  if (color_type == 3 && (plte.empty() || (plte.size() % 3u) != 0)) {
    err = "Invalid PNG PLTE";
    return false;
  }

  const uint64_t stride = static_cast<uint64_t>(w) * bpp;
  const uint64_t raw_size = (stride + 1ULL) * h;
  if (raw_size > 64ULL * 1024 * 1024 || idat.empty()) {
    err = "Invalid PNG image size";
    return false;
  }

  std::vector<uint8_t> raw(static_cast<size_t>(raw_size));
  const size_t dec = tinfl_decompress_mem_to_mem(
      raw.data(), raw.size(), idat.data(), idat.size(),
      TINFL_FLAG_PARSE_ZLIB_HEADER);
  if (dec != raw.size()) {
    err = "Failed decompressing PNG IDAT";
    return false;
  }

  std::vector<uint8_t> prev(static_cast<size_t>(stride), 0);
  std::vector<uint8_t> cur(static_cast<size_t>(stride), 0);
  out_rgba.resize(static_cast<size_t>(w) * h * 4u);

  for (uint32_t y = 0; y < h; ++y) {
    const uint8_t *row = raw.data() + static_cast<size_t>(y) * (stride + 1u);
    const uint8_t ftype = row[0];
    const uint8_t *src = row + 1;
    for (size_t i = 0; i < stride; ++i) {
      const uint8_t x = src[i];
      const uint8_t a = (i >= bpp) ? cur[i - bpp] : 0;
      const uint8_t b = prev[i];
      const uint8_t c = (i >= bpp) ? prev[i - bpp] : 0;
      uint8_t val = x;
      switch (ftype) {
      case 0: val = x; break;
      case 1: val = static_cast<uint8_t>(x + a); break;
      case 2: val = static_cast<uint8_t>(x + b); break;
      case 3: val = static_cast<uint8_t>(x + ((static_cast<int>(a) + b) >> 1)); break;
      case 4: val = static_cast<uint8_t>(x + paeth_predictor(a, b, c)); break;
      default:
        err = "Unsupported PNG scanline filter";
        return false;
      }
      cur[i] = val;
    }

    uint8_t *dst = out_rgba.data() + static_cast<size_t>(y) * w * 4u;
    for (uint32_t x = 0; x < w; ++x) {
      uint8_t r = 0, g = 0, bl = 0, al = 255;
      if (color_type == 0) {
        r = g = bl = cur[x];
      } else if (color_type == 2) {
        r = cur[x * 3u];
        g = cur[x * 3u + 1u];
        bl = cur[x * 3u + 2u];
      } else if (color_type == 3) {
        const size_t idx = cur[x];
        if (idx * 3u + 2u < plte.size()) {
          r = plte[idx * 3u];
          g = plte[idx * 3u + 1u];
          bl = plte[idx * 3u + 2u];
        }
        if (idx < trns.size())
          al = trns[idx];
      } else if (color_type == 4) {
        r = g = bl = cur[x * 2u];
        al = cur[x * 2u + 1u];
      } else {
        r = cur[x * 4u];
        g = cur[x * 4u + 1u];
        bl = cur[x * 4u + 2u];
        al = cur[x * 4u + 3u];
      }
      dst[x * 4u] = r;
      dst[x * 4u + 1u] = g;
      dst[x * 4u + 2u] = bl;
      dst[x * 4u + 3u] = al;
    }
    std::swap(prev, cur);
  }

  out_w = w;
  out_h = h;
  return true;
}

bool encode_png_to_dds(const uint8_t *png, size_t png_len,
                       std::vector<uint8_t> &out_dds, std::string &err) {
  std::vector<uint8_t> rgba;
  uint32_t w = 0, h = 0;
  if (!decode_png_to_rgba(png, png_len, rgba, w, h, err))
    return false;
  if (!encode_rgba_to_dds(rgba.data(), w, h, out_dds)) {
    err = "Failed encoding RGBA pixels to BC7 DDS";
    return false;
  }
  return true;
}

} // namespace max::daemon::ps5_pkg
