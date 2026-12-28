/* Copyright (C) 2026 MaxHEN
 *
 * PS5 FPKG cryptographic & hashing primitives.
 */
#include "ps5_pkg_crypto.hpp"

extern "C" {
#include "sha256.h"
}

#include <algorithm>
#include <cstring>

namespace max::daemon::ps5_pkg {
namespace {

uint32_t rd_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t rd_le64(const uint8_t *p) {
  return static_cast<uint64_t>(rd_le32(p)) |
         (static_cast<uint64_t>(rd_le32(p + 4)) << 32);
}

void wr_le64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i)
    p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
}

uint64_t rotl64(uint64_t x, int n) {
  return (n == 0) ? x : ((x << n) | (x >> (64 - n)));
}

// Standard FIPS-197 AES-128 S-box, inverse S-box, and Rcon.
static constexpr uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b,
    0xfe, 0xd7, 0xab, 0x76, 0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0,
    0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0, 0xb7, 0xfd, 0x93, 0x26,
    0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2,
    0xeb, 0x27, 0xb2, 0x75, 0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0,
    0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84, 0x53, 0xd1, 0x00, 0xed,
    0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f,
    0x50, 0x3c, 0x9f, 0xa8, 0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5,
    0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2, 0xcd, 0x0c, 0x13, 0xec,
    0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14,
    0xde, 0x5e, 0x0b, 0xdb, 0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c,
    0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79, 0xe7, 0xc8, 0x37, 0x6d,
    0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f,
    0x4b, 0xbd, 0x8b, 0x8a, 0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e,
    0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e, 0xe1, 0xf8, 0x98, 0x11,
    0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f,
    0xb0, 0x54, 0xbb, 0x16};

static constexpr uint8_t kInvSbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e,
    0x81, 0xf3, 0xd7, 0xfb, 0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87,
    0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb, 0x54, 0x7b, 0x94, 0x32,
    0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49,
    0x6d, 0x8b, 0xd1, 0x25, 0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16,
    0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92, 0x6c, 0x70, 0x48, 0x50,
    0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05,
    0xb8, 0xb3, 0x45, 0x06, 0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02,
    0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b, 0x3a, 0x91, 0x11, 0x41,
    0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8,
    0x1c, 0x75, 0xdf, 0x6e, 0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89,
    0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b, 0xfc, 0x56, 0x3e, 0x4b,
    0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59,
    0x27, 0x80, 0xec, 0x5f, 0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d,
    0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef, 0xa0, 0xe0, 0x3b, 0x4d,
    0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63,
    0x55, 0x21, 0x0c, 0x7d};

uint8_t xtime(uint8_t x) {
  return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1u)
      r ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return r;
}

void aes128_expand_enc_key(const uint8_t key[16], uint32_t rk[44]) {
  static constexpr uint8_t kRcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10,
                                        0x20, 0x40, 0x80, 0x1b, 0x36};
  for (int i = 0; i < 4; ++i) {
    rk[i] = (static_cast<uint32_t>(key[4 * i]) << 24) |
            (static_cast<uint32_t>(key[4 * i + 1]) << 16) |
            (static_cast<uint32_t>(key[4 * i + 2]) << 8) |
            static_cast<uint32_t>(key[4 * i + 3]);
  }
  for (int i = 4; i < 44; ++i) {
    uint32_t tmp = rk[i - 1];
    if (i % 4 == 0) {
      tmp = (static_cast<uint32_t>(kSbox[(tmp >> 16) & 0xffu]) << 24) |
            (static_cast<uint32_t>(kSbox[(tmp >> 8) & 0xffu]) << 16) |
            (static_cast<uint32_t>(kSbox[tmp & 0xffu]) << 8) |
            static_cast<uint32_t>(kSbox[(tmp >> 24) & 0xffu]);
      tmp ^= static_cast<uint32_t>(kRcon[(i / 4) - 1]) << 24;
    }
    rk[i] = rk[i - 4] ^ tmp;
  }
}

void add_round_key(uint8_t s[16], const uint32_t *rk) {
  for (int c = 0; c < 4; ++c) {
    const uint32_t w = rk[c];
    s[4 * c] ^= static_cast<uint8_t>((w >> 24) & 0xffu);
    s[4 * c + 1] ^= static_cast<uint8_t>((w >> 16) & 0xffu);
    s[4 * c + 2] ^= static_cast<uint8_t>((w >> 8) & 0xffu);
    s[4 * c + 3] ^= static_cast<uint8_t>(w & 0xffu);
  }
}

// 4-KB AES T-tables for fast portable encryption (Te0..Te3).
struct AesTables {
  uint32_t te0[256];
  uint32_t te1[256];
  uint32_t te2[256];
  uint32_t te3[256];
};

const AesTables &get_aes_tables() {
  static const AesTables tbl = []() {
    AesTables t{};
    for (int i = 0; i < 256; ++i) {
      const uint8_t s = kSbox[i];
      const uint8_t s2 = xtime(s);
      const uint8_t s3 = s2 ^ s;
      const uint32_t v0 = (static_cast<uint32_t>(s2) << 24) |
                          (static_cast<uint32_t>(s) << 16) |
                          (static_cast<uint32_t>(s) << 8) |
                          static_cast<uint32_t>(s3);
      t.te0[i] = v0;
      t.te1[i] = (v0 >> 8) | (v0 << 24);
      t.te2[i] = (v0 >> 16) | (v0 << 16);
      t.te3[i] = (v0 >> 24) | (v0 << 8);
    }
    return t;
  }();
  return tbl;
}

inline uint32_t rd_be32_u(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

inline void wr_be32_u(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

void aes128_enc_block(const uint32_t rk[44], const uint8_t in[16],
                      uint8_t out[16]) {
  const AesTables &tbl = get_aes_tables();
  uint32_t s0 = rd_be32_u(in) ^ rk[0];
  uint32_t s1 = rd_be32_u(in + 4) ^ rk[1];
  uint32_t s2 = rd_be32_u(in + 8) ^ rk[2];
  uint32_t s3 = rd_be32_u(in + 12) ^ rk[3];

  for (int r = 1; r <= 9; ++r) {
    const uint32_t t0 = tbl.te0[s0 >> 24] ^ tbl.te1[(s1 >> 16) & 0xffu] ^
                        tbl.te2[(s2 >> 8) & 0xffu] ^ tbl.te3[s3 & 0xffu] ^
                        rk[r * 4];
    const uint32_t t1 = tbl.te0[s1 >> 24] ^ tbl.te1[(s2 >> 16) & 0xffu] ^
                        tbl.te2[(s3 >> 8) & 0xffu] ^ tbl.te3[s0 & 0xffu] ^
                        rk[r * 4 + 1];
    const uint32_t t2 = tbl.te0[s2 >> 24] ^ tbl.te1[(s3 >> 16) & 0xffu] ^
                        tbl.te2[(s0 >> 8) & 0xffu] ^ tbl.te3[s1 & 0xffu] ^
                        rk[r * 4 + 2];
    const uint32_t t3 = tbl.te0[s3 >> 24] ^ tbl.te1[(s0 >> 16) & 0xffu] ^
                        tbl.te2[(s1 >> 8) & 0xffu] ^ tbl.te3[s2 & 0xffu] ^
                        rk[r * 4 + 3];
    s0 = t0;
    s1 = t1;
    s2 = t2;
    s3 = t3;
  }

  const uint32_t f0 = ((static_cast<uint32_t>(kSbox[s0 >> 24]) << 24) |
                       (static_cast<uint32_t>(kSbox[(s1 >> 16) & 0xffu]) << 16) |
                       (static_cast<uint32_t>(kSbox[(s2 >> 8) & 0xffu]) << 8) |
                       static_cast<uint32_t>(kSbox[s3 & 0xffu])) ^ rk[40];
  const uint32_t f1 = ((static_cast<uint32_t>(kSbox[s1 >> 24]) << 24) |
                       (static_cast<uint32_t>(kSbox[(s2 >> 16) & 0xffu]) << 16) |
                       (static_cast<uint32_t>(kSbox[(s3 >> 8) & 0xffu]) << 8) |
                       static_cast<uint32_t>(kSbox[s0 & 0xffu])) ^ rk[41];
  const uint32_t f2 = ((static_cast<uint32_t>(kSbox[s2 >> 24]) << 24) |
                       (static_cast<uint32_t>(kSbox[(s3 >> 16) & 0xffu]) << 16) |
                       (static_cast<uint32_t>(kSbox[(s0 >> 8) & 0xffu]) << 8) |
                       static_cast<uint32_t>(kSbox[s1 & 0xffu])) ^ rk[42];
  const uint32_t f3 = ((static_cast<uint32_t>(kSbox[s3 >> 24]) << 24) |
                       (static_cast<uint32_t>(kSbox[(s0 >> 16) & 0xffu]) << 16) |
                       (static_cast<uint32_t>(kSbox[(s1 >> 8) & 0xffu]) << 8) |
                       static_cast<uint32_t>(kSbox[s2 & 0xffu])) ^ rk[43];
  wr_be32_u(out, f0);
  wr_be32_u(out + 4, f1);
  wr_be32_u(out + 8, f2);
  wr_be32_u(out + 12, f3);
}

void aes128_dec_block(const uint32_t rk[44], const uint8_t in[16],
                      uint8_t out[16]) {
  uint8_t s[16];
  std::memcpy(s, in, 16);
  add_round_key(s, rk + 10 * 4);
  for (int r = 9; r >= 0; --r) {
    uint8_t t = s[13];
    s[13] = s[9];
    s[9] = s[5];
    s[5] = s[1];
    s[1] = t;
    t = s[2];
    s[2] = s[10];
    s[10] = t;
    t = s[6];
    s[6] = s[14];
    s[14] = t;
    t = s[3];
    s[3] = s[7];
    s[7] = s[11];
    s[11] = s[15];
    s[15] = t;
    for (int i = 0; i < 16; ++i)
      s[i] = kInvSbox[s[i]];
    add_round_key(s, rk + r * 4);
    if (r > 0) {
      for (int c = 0; c < 4; ++c) {
        const uint8_t a0 = s[4 * c], a1 = s[4 * c + 1], a2 = s[4 * c + 2],
                      a3 = s[4 * c + 3];
        s[4 * c] = gf_mul(0x0e, a0) ^ gf_mul(0x0b, a1) ^ gf_mul(0x0d, a2) ^
                   gf_mul(0x09, a3);
        s[4 * c + 1] = gf_mul(0x09, a0) ^ gf_mul(0x0e, a1) ^ gf_mul(0x0b, a2) ^
                       gf_mul(0x0d, a3);
        s[4 * c + 2] = gf_mul(0x0d, a0) ^ gf_mul(0x09, a1) ^ gf_mul(0x0e, a2) ^
                       gf_mul(0x0b, a3);
        s[4 * c + 3] = gf_mul(0x0b, a0) ^ gf_mul(0x0d, a1) ^ gf_mul(0x09, a2) ^
                       gf_mul(0x0e, a3);
      }
    }
  }
  std::memcpy(out, s, 16);
}

} // namespace

uint32_t crc32c(const uint8_t *data, size_t len) {
  static const auto kTables = []() {
    std::array<std::array<uint32_t, 256>, 8> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k)
        c = (c & 1u) ? ((c >> 1) ^ 0x82F63B78u) : (c >> 1);
      t[0][i] = c;
    }
    for (size_t s = 1; s < 8; ++s) {
      for (uint32_t i = 0; i < 256; ++i)
        t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xFFu];
    }
    return t;
  }();
  uint32_t crc = 0xFFFFFFFFu;
  size_t i = 0;
  while (i + 8u <= len) {
    uint32_t lo = static_cast<uint32_t>(data[i]) |
                  (static_cast<uint32_t>(data[i + 1]) << 8) |
                  (static_cast<uint32_t>(data[i + 2]) << 16) |
                  (static_cast<uint32_t>(data[i + 3]) << 24);
    uint32_t hi = static_cast<uint32_t>(data[i + 4]) |
                  (static_cast<uint32_t>(data[i + 5]) << 8) |
                  (static_cast<uint32_t>(data[i + 6]) << 16) |
                  (static_cast<uint32_t>(data[i + 7]) << 24);
    lo ^= crc;
    crc = kTables[7][lo & 0xFFu] ^
          kTables[6][(lo >> 8) & 0xFFu] ^
          kTables[5][(lo >> 16) & 0xFFu] ^
          kTables[4][(lo >> 24) & 0xFFu] ^
          kTables[3][hi & 0xFFu] ^
          kTables[2][(hi >> 8) & 0xFFu] ^
          kTables[1][(hi >> 16) & 0xFFu] ^
          kTables[0][(hi >> 24) & 0xFFu];
    i += 8u;
  }
  for (; i < len; ++i)
    crc = (crc >> 8) ^ kTables[0][(crc ^ data[i]) & 0xFFu];
  return ~crc;
}

std::array<uint8_t, 32> sha256(const uint8_t *data, size_t len) {
  SHA256_CTX ctx{};
  sha256_init(&ctx);
  if (data && len > 0)
    sha256_update(&ctx, data, len);
  std::array<uint8_t, 32> out{};
  sha256_final(&ctx, out.data());
  return out;
}

std::array<uint8_t, 32> hmac_sha256(const uint8_t *key, size_t key_len,
                                    const uint8_t *data, size_t data_len) {
  uint8_t k0[64]{};
  if (key_len > 64) {
    const auto hk = sha256(key, key_len);
    std::memcpy(k0, hk.data(), 32);
  } else if (key && key_len > 0) {
    std::memcpy(k0, key, key_len);
  }
  uint8_t ipad[64], opad[64];
  for (size_t i = 0; i < 64; ++i) {
    ipad[i] = k0[i] ^ 0x36u;
    opad[i] = k0[i] ^ 0x5cu;
  }
  SHA256_CTX inner{};
  sha256_init(&inner);
  sha256_update(&inner, ipad, 64);
  if (data && data_len > 0)
    sha256_update(&inner, data, data_len);
  uint8_t ihash[32];
  sha256_final(&inner, ihash);

  SHA256_CTX outer{};
  sha256_init(&outer);
  sha256_update(&outer, opad, 64);
  sha256_update(&outer, ihash, 32);
  std::array<uint8_t, 32> out{};
  sha256_final(&outer, out.data());
  return out;
}

Sha3_256::Sha3_256() = default;

void Sha3_256::absorb() {
  static constexpr uint64_t kRc[24] = {
      0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808AULL,
      0x8000000080008000ULL, 0x000000000000808BULL, 0x0000000080000001ULL,
      0x8000000080008081ULL, 0x8000000000008009ULL, 0x000000000000008AULL,
      0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000AULL,
      0x000000008000808BULL, 0x800000000000008BULL, 0x8000000000008089ULL,
      0x8000000000008003ULL, 0x8000000000008002ULL, 0x8000000000000080ULL,
      0x000000000000800AULL, 0x800000008000000AULL, 0x8000000080008081ULL,
      0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL};
  static constexpr int kRot[24] = {1,  3,  6,  10, 15, 21, 28, 36,
                                   45, 55, 2,  14, 27, 41, 56, 8,
                                   25, 43, 62, 18, 39, 61, 20, 44};
  static constexpr int kLane[24] = {10, 7,  11, 17, 18, 3,  5, 16,
                                    8,  21, 24, 4,  15, 23, 19, 13,
                                    12, 2,  20, 14, 22, 9,  6, 1};
  for (size_t i = 0; i < kRate / 8; ++i)
    state_[i] ^= rd_le64(buf_ + i * 8);

  uint64_t c[5]{};
  for (int round = 0; round < 24; ++round) {
    for (int x = 0; x < 5; ++x)
      c[x] = state_[x] ^ state_[x + 5] ^ state_[x + 10] ^ state_[x + 15] ^
             state_[x + 20];
    for (int x = 0; x < 5; ++x) {
      const uint64_t d = c[(x + 4) % 5] ^ rotl64(c[(x + 1) % 5], 1);
      for (int y = 0; y < 25; y += 5)
        state_[y + x] ^= d;
    }
    uint64_t t = state_[1];
    for (int i = 0; i < 24; ++i) {
      const int j = kLane[i];
      const uint64_t next = state_[j];
      state_[j] = rotl64(t, kRot[i]);
      t = next;
    }
    for (int y = 0; y < 25; y += 5) {
      for (int x = 0; x < 5; ++x)
        c[x] = state_[y + x];
      for (int x = 0; x < 5; ++x)
        state_[y + x] = c[x] ^ (~c[(x + 1) % 5] & c[(x + 2) % 5]);
    }
    state_[0] ^= kRc[round];
  }
}

void Sha3_256::update(const uint8_t *data, size_t len) {
  while (len > 0) {
    const size_t take = std::min(kRate - filled_, len);
    std::memcpy(buf_ + filled_, data, take);
    filled_ += take;
    data += take;
    len -= take;
    if (filled_ == kRate) {
      absorb();
      filled_ = 0;
    }
  }
}

std::array<uint8_t, 32> Sha3_256::finish() {
  std::memset(buf_ + filled_, 0, kRate - filled_);
  buf_[filled_] ^= 0x06u;
  buf_[kRate - 1] ^= 0x80u;
  absorb();
  std::array<uint8_t, 32> out{};
  for (int i = 0; i < 4; ++i)
    wr_le64(out.data() + i * 8, state_[i]);
  return out;
}

std::array<uint8_t, 32> sha3_256(const uint8_t *data, size_t len) {
  Sha3_256 k;
  if (data && len > 0)
    k.update(data, len);
  return k.finish();
}

void aes128_cbc_encrypt(const uint8_t key[16], const uint8_t iv[16],
                        const uint8_t *in, uint8_t *out, size_t len) {
  uint32_t rk[44]{};
  aes128_expand_enc_key(key, rk);
  uint8_t prev[16];
  std::memcpy(prev, iv, 16);
  for (size_t off = 0; off + 16 <= len; off += 16) {
    uint8_t blk[16];
    for (int i = 0; i < 16; ++i)
      blk[i] = in[off + i] ^ prev[i];
    aes128_enc_block(rk, blk, out + off);
    std::memcpy(prev, out + off, 16);
  }
}

Aes128Xts::Aes128Xts(const uint8_t data_key[16], const uint8_t tweak_key[16]) {
  aes128_expand_enc_key(data_key, data_enc_rk_);
  aes128_expand_enc_key(tweak_key, tweak_enc_rk_);
}

void Aes128Xts::crypt_unit(uint8_t *buf, size_t len, uint64_t sector,
                           bool enc) const {
  if (!buf || (len % 16) != 0)
    return;
  uint8_t t[16]{};
  wr_le64(t, sector);
  aes128_enc_block(tweak_enc_rk_, t, t);

  uint64_t lo = rd_le64(t);
  uint64_t hi = rd_le64(t + 8);
  for (size_t off = 0; off < len; off += 16) {
    uint8_t mask[16];
    wr_le64(mask, lo);
    wr_le64(mask + 8, hi);
    for (int i = 0; i < 16; ++i)
      buf[off + i] ^= mask[i];
    if (enc)
      aes128_enc_block(data_enc_rk_, buf + off, buf + off);
    else
      aes128_dec_block(data_enc_rk_, buf + off, buf + off);
    for (int i = 0; i < 16; ++i)
      buf[off + i] ^= mask[i];
    const uint64_t carry = hi >> 63;
    hi = (hi << 1) | (lo >> 63);
    lo <<= 1;
    if (carry)
      lo ^= 0x87ULL;
  }
}

void Aes128Xts::encrypt_unit(uint8_t *buf, size_t len, uint64_t sector) const {
  crypt_unit(buf, len, sector, true);
}

void Aes128Xts::decrypt_unit(uint8_t *buf, size_t len, uint64_t sector) const {
  crypt_unit(buf, len, sector, false);
}

std::array<uint8_t, 32> pfs_gen_crypto_key(const uint8_t ekpfs[32],
                                           const uint8_t seed[16],
                                           uint32_t index) {
  uint8_t d[20]{};
  d[0] = static_cast<uint8_t>(index & 0xffu);
  d[1] = static_cast<uint8_t>((index >> 8) & 0xffu);
  d[2] = static_cast<uint8_t>((index >> 16) & 0xffu);
  d[3] = static_cast<uint8_t>((index >> 24) & 0xffu);
  std::memcpy(d + 4, seed, 16);
  return hmac_sha256(ekpfs, 32, d, sizeof(d));
}

void pfs_gen_enc_key(const uint8_t ekpfs[32], const uint8_t seed[16],
                     bool new_crypt, uint8_t out_tweak_key[16],
                     uint8_t out_data_key[16]) {
  std::array<uint8_t, 32> base{};
  if (new_crypt) {
    base = hmac_sha256(ekpfs, 32, seed, 16);
  } else {
    std::memcpy(base.data(), ekpfs, 32);
  }
  const auto enc = pfs_gen_crypto_key(base.data(), seed, 1);
  std::memcpy(out_tweak_key, enc.data(), 16);
  std::memcpy(out_data_key, enc.data() + 16, 16);
}

std::array<uint8_t, 32> pfs_gen_sign_key(const uint8_t ekpfs[32],
                                         const uint8_t seed[16],
                                         bool new_crypt) {
  std::array<uint8_t, 32> base{};
  if (new_crypt) {
    base = hmac_sha256(ekpfs, 32, seed, 16);
  } else {
    std::memcpy(base.data(), ekpfs, 32);
  }
  return pfs_gen_crypto_key(base.data(), seed, 2);
}

std::array<uint8_t, 32> compute_pkg_key(const std::string &cid,
                                        const std::string &passcode,
                                        uint32_t index) {
  uint8_t idx_be[4];
  wr_be32_u(idx_be, index);
  const auto h_idx = sha3_256(idx_be, 4);
  uint8_t cid_pad[48]{};
  std::memcpy(cid_pad, cid.data(), std::min<size_t>(cid.size(), 48));
  const auto h_cid = sha3_256(cid_pad, sizeof(cid_pad));
  uint8_t buf[96]{};
  std::memcpy(buf, h_idx.data(), 32);
  std::memcpy(buf + 32, h_cid.data(), 32);
  std::memcpy(buf + 64, passcode.data(), std::min<size_t>(passcode.size(), 32));
  return sha3_256(buf, sizeof(buf));
}

} // namespace max::daemon::ps5_pkg
