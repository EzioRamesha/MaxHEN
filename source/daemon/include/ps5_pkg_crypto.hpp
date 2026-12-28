/* Copyright (C) 2026 MaxHEN
 *
 * PS5 FPKG cryptographic & hashing primitives (CRC32C, SHA-256, HMAC-SHA256,
 * SHA3-256, AES-128-CBC, AES-128-XTS, and PFS key derivation).
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace max::daemon::ps5_pkg {

uint32_t crc32c(const uint8_t *data, size_t len);

std::array<uint8_t, 32> sha256(const uint8_t *data, size_t len);
std::array<uint8_t, 32> hmac_sha256(const uint8_t *key, size_t key_len,
                                    const uint8_t *data, size_t data_len);

class Sha3_256 {
public:
  Sha3_256();
  void update(const uint8_t *data, size_t len);
  std::array<uint8_t, 32> finish();

private:
  void absorb();
  static constexpr size_t kRate = 136;
  uint64_t state_[25]{};
  uint8_t buf_[kRate]{};
  size_t filled_ = 0;
};

std::array<uint8_t, 32> sha3_256(const uint8_t *data, size_t len);

void aes128_cbc_encrypt(const uint8_t key[16], const uint8_t iv[16],
                        const uint8_t *in, uint8_t *out, size_t len);

class Aes128Xts {
public:
  Aes128Xts(const uint8_t data_key[16], const uint8_t tweak_key[16]);
  void encrypt_unit(uint8_t *buf, size_t len, uint64_t sector) const;
  void decrypt_unit(uint8_t *buf, size_t len, uint64_t sector) const;

private:
  void crypt_unit(uint8_t *buf, size_t len, uint64_t sector, bool enc) const;
  uint32_t data_enc_rk_[44]{};
  uint32_t tweak_enc_rk_[44]{};
};

// PFS key derivation matching Packwright.Pkg / LibProsperoPkg.
std::array<uint8_t, 32> pfs_gen_crypto_key(const uint8_t ekpfs[32],
                                           const uint8_t seed[16],
                                           uint32_t index);
void pfs_gen_enc_key(const uint8_t ekpfs[32], const uint8_t seed[16],
                     bool new_crypt, uint8_t out_tweak_key[16],
                     uint8_t out_data_key[16]);
std::array<uint8_t, 32> pfs_gen_sign_key(const uint8_t ekpfs[32],
                                         const uint8_t seed[16],
                                         bool new_crypt);

std::array<uint8_t, 32> compute_pkg_key(const std::string &cid,
                                        const std::string &passcode,
                                        uint32_t index);

} // namespace max::daemon::ps5_pkg
