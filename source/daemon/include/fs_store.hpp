/* Copyright (C) 2026 MaxHEN
 *
 * Deep FsStore module: path-protection, FNV-1a/SHA-256 hashing, HTTP byte-range
 * parsing, and optimistic-concurrency atomic text file read/write.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace max::daemon::fs_store {

bool is_protected_system_path(const std::string &path);

uint64_t fnv1a_bytes(const void *data, size_t len);
std::string fnv1a_hex(uint64_t h);
bool fnv1a_file(const std::string &path, uint64_t &out_hash,
                uint64_t &out_size);
bool sha256_file_hex(const std::string &path, std::string &out_hex);

struct HttpByteRange {
  bool present = false;
  bool valid = false;
  uint64_t start = 0;
  uint64_t end = 0;
};

HttpByteRange parse_http_byte_range(const std::string &range_header,
                                    uint64_t total_size);

struct FsTextReadResult {
  bool ok = false;
  int http_status = 200;
  std::string content;
  std::string etag;
  uint64_t size = 0;
  std::string error;
};

FsTextReadResult read_text_file(const std::string &path,
                                size_t max_bytes = 512u * 1024u);

struct FsTextWriteResult {
  bool ok = false;
  int http_status = 200;
  std::string etag;
  uint64_t size = 0;
  std::string error;
};

FsTextWriteResult write_text_file_optimistic(const std::string &path,
                                             const std::string &content,
                                             const std::string &expected_etag);

} // namespace max::daemon::fs_store
