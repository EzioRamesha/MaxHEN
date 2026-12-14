#include "aob_pattern.hpp"

#include <cctype>

namespace max::daemon::aob {

namespace {

uint8_t hex_nibble(char c) {
  if (c >= '0' && c <= '9')
    return static_cast<uint8_t>(c - '0');
  c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return static_cast<uint8_t>(10 + (c - 'a'));
}

bool match_at(const CompiledAob &pat, const uint8_t *buf, size_t pos) {
  const size_t n = pat.bytes.size();
  for (size_t j = 0; j < n; ++j) {
    if (!pat.bytes[j].wildcard && buf[pos + j] != pat.bytes[j].value)
      return false;
  }
  return true;
}

} // namespace

bool parse_pattern(std::string_view pattern, CompiledAob &out) {
  out.bytes.clear();
  size_t i = 0;
  const size_t n = pattern.size();
  while (i < n) {
    while (i < n && (pattern[i] == ' ' || pattern[i] == '\t' ||
                     pattern[i] == '\r' || pattern[i] == '\n' ||
                     pattern[i] == ',' || pattern[i] == '-' ||
                     pattern[i] == ':')) {
      ++i;
    }
    if (i >= n)
      break;
    if (pattern[i] == '?') {
      ++i;
      if (i < n && pattern[i] == '?')
        ++i;
      out.bytes.push_back({0, true});
      continue;
    }
    if (i + 1 >= n ||
        !std::isxdigit(static_cast<unsigned char>(pattern[i])) ||
        !std::isxdigit(static_cast<unsigned char>(pattern[i + 1]))) {
      out.bytes.clear();
      return false;
    }
    const uint8_t byte = static_cast<uint8_t>((hex_nibble(pattern[i]) << 4) |
                                              hex_nibble(pattern[i + 1]));
    out.bytes.push_back({byte, false});
    i += 2;
  }
  return !out.bytes.empty();
}

size_t find_first(const CompiledAob &pat, const uint8_t *buf, size_t len,
                  size_t start_off) {
  const size_t pat_len = pat.bytes.size();
  if (pat_len == 0 || buf == nullptr || start_off + pat_len > len)
    return std::string::npos;
  const size_t limit = len - pat_len;
  const PatternByte first = pat.bytes[0];
  for (size_t i = start_off; i <= limit; ++i) {
    if (!first.wildcard && buf[i] != first.value)
      continue;
    if (match_at(pat, buf, i))
      return i;
  }
  return std::string::npos;
}

void find_all(const CompiledAob &pat, const uint8_t *buf, size_t len,
              std::vector<size_t> &out_offsets, size_t max_hits) {
  const size_t pat_len = pat.bytes.size();
  if (pat_len == 0 || buf == nullptr || pat_len > len)
    return;
  const size_t limit = len - pat_len;
  const PatternByte first = pat.bytes[0];
  for (size_t i = 0; i <= limit; ++i) {
    if (!first.wildcard && buf[i] != first.value)
      continue;
    if (match_at(pat, buf, i)) {
      out_offsets.push_back(i);
      if (max_hits > 0 && out_offsets.size() >= max_hits)
        return;
    }
  }
}

} // namespace max::daemon::aob
