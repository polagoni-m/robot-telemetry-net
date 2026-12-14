// Deterministic test payloads: message `seq` of length `len` always has the
// same bytes, so a receiver (or a log reader) can verify every byte without
// keeping a copy. Bytes [0, 8) carry seq big-endian when len >= 8, and the
// last 4 bytes carry a CRC-32 of everything before them when len >= 12.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rtn/byte_order.hpp"
#include "rtn/crc32.hpp"

namespace rtn {

inline std::uint8_t pattern_byte(std::uint64_t seq, std::size_t i) {
  const std::uint64_t x = seq * 0x9E3779B97F4A7C15ULL + i * 0xBF58476D1CE4E5B9ULL;
  return static_cast<std::uint8_t>(x >> 56);
}

inline void fill_pattern(std::uint8_t* p, std::size_t len, std::uint64_t seq) {
  std::size_t i = 0;
  if (len >= 8) {
    put_u64(p, seq);
    i = 8;
  }
  const std::size_t body_end = len >= 12 ? len - 4 : len;
  for (; i < body_end; ++i) p[i] = pattern_byte(seq, i);
  if (len >= 12) put_u32(p + len - 4, crc32(p, len - 4));
}

/// True when p[0, len) is exactly fill_pattern(len, seq).
inline bool check_pattern(const std::uint8_t* p, std::size_t len, std::uint64_t seq) {
  std::size_t i = 0;
  if (len >= 8) {
    if (get_u64(p) != seq) return false;
    i = 8;
  }
  const std::size_t body_end = len >= 12 ? len - 4 : len;
  for (; i < body_end; ++i) {
    if (p[i] != pattern_byte(seq, i)) return false;
  }
  return len < 12 || get_u32(p + len - 4) == crc32(p, len - 4);
}

}  // namespace rtn
