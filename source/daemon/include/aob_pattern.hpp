#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace max::daemon::aob {

struct PatternByte {
  uint8_t value = 0;
  bool wildcard = false;
};

struct CompiledAob {
  std::vector<PatternByte> bytes;

  bool empty() const { return bytes.empty(); }
  size_t size() const { return bytes.size(); }
};

bool parse_pattern(std::string_view pattern, CompiledAob &out);

size_t find_first(const CompiledAob &pat, const uint8_t *buf, size_t len,
                  size_t start_off = 0);

void find_all(const CompiledAob &pat, const uint8_t *buf, size_t len,
              std::vector<size_t> &out_offsets, size_t max_hits = 0);

} // namespace max::daemon::aob
