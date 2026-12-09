/*
Copyright (C) 2026 ItsJokerZz

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.
*/

#include "folders.hpp"

#include <max/log.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

#if defined(PS5) || defined(__PROSPERO__)

#include <dirent.h>
#include <sys/stat.h>

namespace max::shellui::folders {
namespace {
constexpr int kCard = 512;
constexpr int kPad = 12;
constexpr int kGap = 8;
constexpr int kCell = (kCard - 2 * kPad - kGap) / 2;
constexpr uint32_t kCardVersion = 6;
constexpr int kGlyphCanvas = 64;
constexpr int kGlyphBox = 52;
constexpr int kGlyphWidth = 96;
constexpr int kGlyphCell = 166;
constexpr char kIconDir[] = "/user/data/MaxHEN/assets/folders/";
constexpr char kGlyph[] = "/user/data/MaxHEN/assets/icon_xml_folder.png";
constexpr size_t kMaxIcon = 8u * 1024 * 1024;

struct Bits {
  const uint8_t *data;
  size_t size, pos = 0;
  uint32_t buffer = 0;
  int count = 0;
  bool bad = false;

  int get(int need) {
    while (count < need) {
      if (pos >= size) {
        bad = true;
        return 0;
      }

      buffer |= (uint32_t)data[pos++] << count;
      count += 8;
    }

    int value = buffer & ((1u << need) - 1);

    buffer >>= need;
    count -= need;

    return value;
  }
};

struct Huffman {
  uint16_t count[16];
  uint16_t symbol[288];
};

void build(Huffman &h, const uint8_t *lengths, int n) {
  uint16_t offsets[16];

  memset(h.count, 0, sizeof(h.count));

  for (int i = 0; i < n; i++)
    h.count[lengths[i]]++;

  h.count[0] = 0;
  offsets[1] = 0;

  for (int i = 1; i < 15; i++)
    offsets[i + 1] = offsets[i] + h.count[i];

  for (int i = 0; i < n; i++)
    if (lengths[i])
      h.symbol[offsets[lengths[i]]++] = i;
}

int decode(Bits &bits, const Huffman &h) {
  int code = 0, first = 0, index = 0;

  for (int len = 1; len < 16; len++) {
    code |= bits.get(1);

    if (bits.bad)
      return -1;

    int count = h.count[len];

    if (code - count < first)
      return h.symbol[index + (code - first)];

    index += count;
    first += count;
    first <<= 1;
    code <<= 1;
  }

  return -1;
}

constexpr uint16_t kLengthBase[] = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                    15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                    67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr uint16_t kLengthExtra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1,
                                     1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
                                     4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint16_t kDistBase[] = {
    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr uint16_t kDistExtra[] = {0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                   4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                   9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool inflate_block(Bits &bits, std::vector<uint8_t> &out, const Huffman &lit,
                   const Huffman &dist) {
  for (;;) {
    int symbol = decode(bits, lit);

    if (symbol < 0)
      return false;

    if (symbol < 256) {
      out.push_back((uint8_t)symbol);
    } else if (symbol == 256) {
      return true;
    } else {
      symbol -= 257;

      if (symbol >= 29)
        return false;

      int length = kLengthBase[symbol] + bits.get(kLengthExtra[symbol]);
      int d = decode(bits, dist);

      if (d < 0 || d >= 30)
        return false;

      size_t back = kDistBase[d] + bits.get(kDistExtra[d]);

      if (bits.bad || back > out.size() || out.size() > kMaxIcon * 2)
        return false;

      for (int i = 0; i < length; i++)
        out.push_back(out[out.size() - back]);
    }

    if (bits.bad)
      return false;
  }
}

bool inflate(const uint8_t *data, size_t size, std::vector<uint8_t> &out) {
  Bits bits{data, size};
  int last;

  do {
    last = bits.get(1);

    int type = bits.get(2);

    if (bits.bad)
      return false;

    if (type == 0) {
      bits.buffer = 0;
      bits.count = 0;

      if (bits.pos + 4 > size)
        return false;

      unsigned len = data[bits.pos] | (data[bits.pos + 1] << 8);

      bits.pos += 4;

      if (bits.pos + len > size)
        return false;

      out.insert(out.end(), data + bits.pos, data + bits.pos + len);
      bits.pos += len;
    } else if (type == 1) {
      uint8_t lengths[288];
      Huffman lit, dist;

      for (int i = 0; i < 144; i++)
        lengths[i] = 8;

      for (int i = 144; i < 256; i++)
        lengths[i] = 9;

      for (int i = 256; i < 280; i++)
        lengths[i] = 7;

      for (int i = 280; i < 288; i++)
        lengths[i] = 8;

      build(lit, lengths, 288);

      for (int i = 0; i < 30; i++)
        lengths[i] = 5;

      build(dist, lengths, 30);

      if (!inflate_block(bits, out, lit, dist))
        return false;
    } else if (type == 2) {
      static constexpr uint8_t order[19] = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                            11, 4,  12, 3, 13, 2, 14, 1, 15};
      uint8_t lengths[320] = {};
      Huffman code, lit, dist;
      int nlen = bits.get(5) + 257, ndist = bits.get(5) + 1,
          ncode = bits.get(4) + 4;

      if (nlen > 286 || ndist > 30)
        return false;

      for (int i = 0; i < ncode; i++)
        lengths[order[i]] = bits.get(3);

      build(code, lengths, 19);

      memset(lengths, 0, sizeof(lengths));

      int index = 0;

      while (index < nlen + ndist) {
        int symbol = decode(bits, code);

        if (symbol < 0)
          return false;

        if (symbol < 16) {
          lengths[index++] = symbol;
        } else {
          int repeat, value = 0;

          if (symbol == 16) {
            if (!index)
              return false;

            value = lengths[index - 1];
            repeat = 3 + bits.get(2);
          } else if (symbol == 17) {
            repeat = 3 + bits.get(3);
          } else {
            repeat = 11 + bits.get(7);
          }

          if (index + repeat > nlen + ndist)
            return false;

          while (repeat--)
            lengths[index++] = value;
        }
      }

      build(lit, lengths, nlen);
      build(dist, lengths + nlen, ndist);

      if (!inflate_block(bits, out, lit, dist))
        return false;
    } else {
      return false;
    }
  } while (!last);

  return true;
}

uint32_t be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

struct Image {
  int width = 0, height = 0;
  std::vector<uint8_t> rgba;
};

std::string read_text_file(const std::string &path) {
  FILE *fp = std::fopen(path.c_str(), "rb");
  if (!fp)
    return {};
  std::string out;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0 && out.size() <= kMaxIcon)
    out.append(buf, n);
  std::fclose(fp);
  return out;
}

bool decode_png(const std::string &file, Image &image) {
  std::string data = read_text_file(file);

  if (data.size() < 33 || data.size() > kMaxIcon ||
      memcmp(data.data(), "\x89PNG\r\n\x1a\n", 8) != 0)
    return false;

  const uint8_t *bytes = (const uint8_t *)data.data();
  size_t pos = 8;
  int depth = 0, type = 0, interlace = 0;
  std::vector<uint8_t> idat, palette;

  while (pos + 12 <= data.size()) {
    uint32_t len = be32(bytes + pos);
    const uint8_t *tag = bytes + pos + 4;
    const uint8_t *body = bytes + pos + 8;

    if (len > data.size() || pos + 12 + len > data.size())
      return false;

    if (!memcmp(tag, "IHDR", 4) && len >= 13) {
      image.width = be32(body);
      image.height = be32(body + 4);
      depth = body[8];
      type = body[9];
      interlace = body[12];
    } else if (!memcmp(tag, "PLTE", 4)) {
      palette.assign(body, body + len);
    } else if (!memcmp(tag, "IDAT", 4)) {
      idat.insert(idat.end(), body, body + len);
    } else if (!memcmp(tag, "IEND", 4)) {
      break;
    }

    pos += 12 + len;
  }

  int channels = type == 6 ? 4 : type == 2 ? 3 : type == 3 ? 1 : 0;

  if (depth != 8 || interlace || !channels || image.width <= 0 ||
      image.height <= 0 || image.width > 4096 || image.height > 4096 ||
      idat.size() < 6 || (type == 3 && palette.size() < 3))
    return false;

  std::vector<uint8_t> raw;

  if (!inflate(idat.data() + 2, idat.size() - 2, raw))
    return false;

  size_t stride = (size_t)image.width * channels;

  if (raw.size() < (stride + 1) * image.height)
    return false;

  std::vector<uint8_t> pixels(stride * image.height);

  for (int y = 0; y < image.height; y++) {
    const uint8_t *in = raw.data() + y * (stride + 1);
    uint8_t *row = pixels.data() + y * stride;
    const uint8_t *up = y ? row - stride : nullptr;

    for (size_t x = 0; x < stride; x++) {
      int a = x >= (size_t)channels ? row[x - channels] : 0;
      int b = up ? up[x] : 0;
      int c = up && x >= (size_t)channels ? up[x - channels] : 0;
      int value = in[x + 1];

      switch (in[0]) {
      case 1:
        value += a;
        break;
      case 2:
        value += b;
        break;
      case 3:
        value += (a + b) / 2;
        break;
      case 4: {
        int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);

        value += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
        break;
      }
      default:
        break;
      }

      row[x] = (uint8_t)value;
    }
  }

  image.rgba.resize((size_t)image.width * image.height * 4);

  for (size_t i = 0; i < (size_t)image.width * image.height; i++) {
    const uint8_t *src = pixels.data() + i * channels;
    uint8_t *dst = image.rgba.data() + i * 4;

    if (type == 3) {
      size_t at = (size_t)src[0] * 3;

      if (at + 2 >= palette.size())
        at = 0;

      dst[0] = palette[at];
      dst[1] = palette[at + 1];
      dst[2] = palette[at + 2];
      dst[3] = 255;
    } else {
      dst[0] = src[0];
      dst[1] = src[1];
      dst[2] = src[2];
      dst[3] = type == 6 ? src[3] : 255;
    }
  }

  return true;
}

uint32_t crc32(uint32_t crc, const uint8_t *data, size_t size) {
  static uint32_t table[256];
  static bool ready = false;

  if (!ready) {
    for (uint32_t n = 0; n < 256; n++) {
      uint32_t c = n;

      for (int k = 0; k < 8; k++)
        c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;

      table[n] = c;
    }

    ready = true;
  }

  crc = ~crc;

  for (size_t i = 0; i < size; i++)
    crc = table[(crc ^ data[i]) & 0xff] ^ (crc >> 8);

  return ~crc;
}

void put32(std::string &out, uint32_t v) {
  out.push_back((char)(v >> 24));
  out.push_back((char)(v >> 16));
  out.push_back((char)(v >> 8));
  out.push_back((char)v);
}

void chunk(std::string &out, const char *tag, const std::string &body) {
  put32(out, (uint32_t)body.size());

  size_t start = out.size();

  out.append(tag, 4);
  out += body;

  put32(out, crc32(0, (const uint8_t *)out.data() + start, out.size() - start));
}

struct BitOut {
  std::string out;
  uint32_t buffer = 0;
  int count = 0;

  void put(uint32_t value, int bits) {
    buffer |= value << count;
    count += bits;

    while (count >= 8) {
      out.push_back((char)(buffer & 0xff));
      buffer >>= 8;
      count -= 8;
    }
  }

  void code(uint32_t value, int bits) {
    uint32_t reversed = 0;

    for (int i = 0; i < bits; i++)
      reversed = (reversed << 1) | ((value >> i) & 1);

    put(reversed, bits);
  }

  void symbol(int sym) {
    if (sym < 144)
      code(0x30 + sym, 8);
    else if (sym < 256)
      code(0x190 + sym - 144, 9);
    else if (sym < 280)
      code(sym - 256, 7);
    else
      code(0xc0 + sym - 280, 8);
  }

  void finish() {
    if (count)
      out.push_back((char)(buffer & 0xff));

    buffer = 0;
    count = 0;
  }
};

std::string deflate(const std::string &data) {
  constexpr int kHash = 15;
  constexpr int kWindow = 32768;
  constexpr int kChain = 24;
  const uint8_t *d = (const uint8_t *)data.data();
  int size = (int)data.size();
  std::vector<int> head(1 << kHash, -1), prev(size, -1);
  BitOut bits;

  bits.put(1, 1);
  bits.put(1, 2);

  auto hash = [&](int i) {
    return (int)((((uint32_t)d[i] << 16 | (uint32_t)d[i + 1] << 8 | d[i + 2]) *
                  2654435761u) >>
                 (32 - kHash));
  };

  auto insert = [&](int i) {
    if (i + 2 < size) {
      int h = hash(i);

      prev[i] = head[h];
      head[h] = i;
    }
  };

  int i = 0;

  while (i < size) {
    int best = 0, where = 0;

    if (i + 2 < size) {
      int candidate = head[hash(i)];

      for (int step = 0; candidate >= 0 && step < kChain; step++) {
        if (i - candidate > kWindow)
          break;

        int length = 0;

        while (length < 258 && i + length < size &&
               d[candidate + length] == d[i + length])
          length++;

        if (length > best) {
          best = length;
          where = candidate;
        }

        candidate = prev[candidate];
      }
    }

    if (best >= 3) {
      int j = 28;

      if (best != 258)
        for (j = 27; j > 0 && kLengthBase[j] > best; j--)
          ;

      bits.symbol(257 + j);
      bits.put(best - kLengthBase[j], kLengthExtra[j]);

      int distance = i - where, k = 29;

      while (k > 0 && kDistBase[k] > distance)
        k--;

      bits.code(k, 5);
      bits.put(distance - kDistBase[k], kDistExtra[k]);

      for (int n = 0; n < best; n++)
        insert(i + n);

      i += best;
    } else {
      bits.symbol(d[i]);
      insert(i);
      i++;
    }
  }

  bits.symbol(256);
  bits.finish();

  return bits.out;
}

std::string encode_png(const std::vector<uint8_t> &rgba, int size) {
  std::string raw;

  for (int y = 0; y < size; y++) {
    raw.push_back(1);

    for (int x = 0; x < size; x++)
      for (int c = 0; c < 3; c++) {
        int now = rgba[((size_t)y * size + x) * 4 + c];
        int left = x ? rgba[((size_t)y * size + x - 1) * 4 + c] : 0;

        raw.push_back((char)(uint8_t)(now - left));
      }
  }

  std::string z = "\x78\x5e";
  uint32_t a = 1, b = 0;

  for (unsigned char c : raw) {
    a = (a + c) % 65521;
    b = (b + a) % 65521;
  }

  z += deflate(raw);
  put32(z, (b << 16) | a);

  std::string header;

  put32(header, size);
  put32(header, size);
  header.push_back(8);
  header.push_back(2);
  header.push_back(0);
  header.push_back(0);
  header.push_back(0);

  std::string out(8, '\0');

  memcpy(out.data(), "\x89PNG\r\n\x1a\n", 8);

  chunk(out, "IHDR", header);
  chunk(out, "IDAT", z);
  chunk(out, "IEND", "");

  return out;
}

void enlarge(std::vector<uint8_t> &card, const Image &image, int left, int top,
             int cell) {
  const float gain = (float)cell / image.width;

  for (int y = 0; y < cell; y++) {
    float fy = std::clamp((y + 0.5f) * image.height / cell - 0.5f, 0.0f,
                          image.height - 1.0f);
    int y0 = (int)fy, y1 = std::min(y0 + 1, image.height - 1);
    float wy = fy - y0;

    for (int x = 0; x < cell; x++) {
      float fx = std::clamp((x + 0.5f) * image.width / cell - 0.5f, 0.0f,
                            image.width - 1.0f);
      int x0 = (int)fx, x1 = std::min(x0 + 1, image.width - 1);
      float wx = fx - x0;
      const int corners[4][2] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y1}};
      const float weights[4] = {(1 - wx) * (1 - wy), wx * (1 - wy),
                                (1 - wx) * wy, wx * wy};
      float sum[4] = {};

      for (int i = 0; i < 4; i++) {
        const uint8_t *p =
            image.rgba.data() +
            ((size_t)corners[i][1] * image.width + corners[i][0]) * 4;
        float cover = weights[i] * p[3];

        for (int c = 0; c < 3; c++)
          sum[c] += cover * p[c];

        sum[3] += cover;
      }

      uint8_t *dst = card.data() + ((size_t)(top + y) * kCard + left + x) * 4;
      float alpha = std::clamp((sum[3] - 127.5f) * gain + 127.5f, 0.0f, 255.0f);

      if (sum[3] > 0.0f)
        for (int c = 0; c < 3; c++)
          dst[c] =
              (uint8_t)((sum[c] / sum[3] * alpha + dst[c] * (255.0f - alpha)) /
                            255.0f +
                        0.5f);

      dst[3] = 255;
    }
  }
}

void paint(std::vector<uint8_t> &card, const Image &image, int left, int top,
           int cell) {
  if (cell > image.width && cell > image.height) {
    enlarge(card, image, left, top, cell);
    return;
  }

  for (int y = 0; y < cell; y++) {
    int y0 = y * image.height / cell;
    int y1 = std::max(y0 + 1, (y + 1) * image.height / cell);

    for (int x = 0; x < cell; x++) {
      int x0 = x * image.width / cell;
      int x1 = std::max(x0 + 1, (x + 1) * image.width / cell);
      unsigned sum[4] = {}, n = 0;

      for (int sy = y0; sy < y1; sy++)
        for (int sx = x0; sx < x1; sx++) {
          const uint8_t *p =
              image.rgba.data() + ((size_t)sy * image.width + sx) * 4;

          for (int c = 0; c < 4; c++)
            sum[c] += p[c];

          n++;
        }

      uint8_t *dst = card.data() + ((size_t)(top + y) * kCard + left + x) * 4;
      unsigned alpha = sum[3] / n;

      for (int c = 0; c < 3; c++)
        dst[c] = (uint8_t)((sum[c] / n * alpha + dst[c] * (255 - alpha)) / 255);

      dst[3] = 255;
    }
  }
}
}

std::string folder_icon(const std::vector<std::string> &titles) {
  std::vector<std::string> files;

  for (const std::string &title : titles) {
    if (files.size() == 3)
      break;

    for (const std::string &file :
         {"/user/appmeta/" + title + "/icon0.png",
          "/user/app/" + title + "/sce_sys/icon0.png"})
      if (access(file.c_str(), R_OK) == 0) {
        files.push_back(file);
        break;
      }
  }

  uint32_t hash = 2166136261u;

  for (const std::string &file : files)
    for (unsigned char c : file)
      hash = (hash ^ c) * 16777619u;

  hash = (hash ^ kCardVersion) * 16777619u;

  char name[64];

  snprintf(name, sizeof(name), "%sfolder_%08x.png", kIconDir, hash);

  if (access(name, R_OK) == 0)
    return name;

  std::vector<uint8_t> card((size_t)kCard * kCard * 4);

  for (size_t i = 0; i < card.size(); i += 4) {
    card[i] = 38;
    card[i + 1] = 40;
    card[i + 2] = 48;
    card[i + 3] = 255;
  }

  int placed = 0;

  for (size_t i = 0; i < files.size(); i++) {
    Image image;

    if (!decode_png(files[i], image)) {
      LOG_WARN("[Folders] Could not read %s for the folder icon",
              files[i].c_str());
      continue;
    }

    paint(card, image, kPad + (placed % 2) * (kCell + kGap),
          kPad + (placed / 2) * (kCell + kGap), kCell);
    placed++;
  }

  if (!placed && !files.empty()) {
    LOG_WARN("[Folders] No title icon could be decoded");
    return {};
  }

  int left = kPad + (kCell + kGap);
  int top = kPad + (kCell + kGap);

  Image glyph;

  if (decode_png(kGlyph, glyph)) {
    int size = kCell * kGlyphWidth * kGlyphCanvas / (kGlyphCell * kGlyphBox);

    paint(card, glyph, left + (kCell - size) / 2, top + (kCell - size) / 2,
          size);
  } else
    LOG_WARN("[Folders] Could not read %s for the folder icon", kGlyph);

  mkdir(kIconDir, 0777);
  chmod(kIconDir, 0777);

  std::string png = encode_png(card, kCard);
  std::string temp = std::string(name) + ".tmp";
  FILE *file = fopen(temp.c_str(), "wb");

  if (!file) {
    LOG_WARN("[Folders] Could not create %s: %s", temp.c_str(),
            strerror(errno));
    return {};
  }

  bool written = fwrite(png.data(), 1, png.size(), file) == png.size();

  written = fclose(file) == 0 && written;

  if (!written || rename(temp.c_str(), name) != 0) {
    LOG_WARN("[Folders] Could not write %s: %s", name, strerror(errno));
    remove(temp.c_str());
    return {};
  }

  LOG_INFO(
          "[Folders] Built %s from %d of %lu title icon(s), %lu title(s) in "
          "the folder, %lu bytes",
          name, placed, (unsigned long)files.size(),
          (unsigned long)titles.size(), (unsigned long)png.size());

  return name;
}

void folder_icons_prune(const std::vector<std::string> &keep) {
  DIR *dir = opendir(kIconDir);

  if (!dir)
    return;

  std::vector<std::string> stale;

  while (dirent *entry = readdir(dir)) {
    std::string name = std::string(kIconDir) + entry->d_name;

    if (!strncmp(entry->d_name, "folder_", 7) &&
        std::find(keep.begin(), keep.end(), name) == keep.end())
      stale.push_back(name);
  }

  closedir(dir);

  for (const std::string &name : stale)
    remove(name.c_str());
}

} // namespace max::shellui::folders

#endif
