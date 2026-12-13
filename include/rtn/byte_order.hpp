// Explicit big-endian (network byte order) serialization helpers.
//
// Every multi-byte field on the wire is written byte by byte with shifts, so the
// encoding is identical on little- and big-endian hosts and never depends on
// struct layout, padding or alignment. Floats are moved through memcpy into an
// integer of the same width (the only portable type pun in C++17) and then
// written like any other integer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace rtn {

inline void put_u8(std::uint8_t* p, std::uint8_t v) {
  p[0] = v;
}

inline void put_u16(std::uint8_t* p, std::uint16_t v) {
  p[0] = static_cast<std::uint8_t>(v >> 8);
  p[1] = static_cast<std::uint8_t>(v);
}

inline void put_u32(std::uint8_t* p, std::uint32_t v) {
  p[0] = static_cast<std::uint8_t>(v >> 24);
  p[1] = static_cast<std::uint8_t>(v >> 16);
  p[2] = static_cast<std::uint8_t>(v >> 8);
  p[3] = static_cast<std::uint8_t>(v);
}

inline void put_u64(std::uint8_t* p, std::uint64_t v) {
  put_u32(p, static_cast<std::uint32_t>(v >> 32));
  put_u32(p + 4, static_cast<std::uint32_t>(v));
}

inline void put_f32(std::uint8_t* p, float f) {
  static_assert(sizeof(float) == sizeof(std::uint32_t), "IEEE-754 binary32 expected");
  std::uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof bits);
  put_u32(p, bits);
}

inline std::uint8_t get_u8(const std::uint8_t* p) {
  return p[0];
}

inline std::uint16_t get_u16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>((static_cast<unsigned>(p[0]) << 8) | static_cast<unsigned>(p[1]));
}

inline std::uint32_t get_u32(const std::uint8_t* p) {
  return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

inline std::uint64_t get_u64(const std::uint8_t* p) {
  return (static_cast<std::uint64_t>(get_u32(p)) << 32) | get_u32(p + 4);
}

inline float get_f32(const std::uint8_t* p) {
  const std::uint32_t bits = get_u32(p);
  float f = 0.0F;
  std::memcpy(&f, &bits, sizeof f);
  return f;
}

/// Append-only writer used to build variable-length payloads.
class ByteWriter {
 public:
  void u8(std::uint8_t v) { buf_.push_back(v); }
  void u16(std::uint16_t v) {
    grow(2, [&](std::uint8_t* p) { put_u16(p, v); });
  }
  void u32(std::uint32_t v) {
    grow(4, [&](std::uint8_t* p) { put_u32(p, v); });
  }
  void u64(std::uint64_t v) {
    grow(8, [&](std::uint8_t* p) { put_u64(p, v); });
  }
  void f32(float v) {
    grow(4, [&](std::uint8_t* p) { put_f32(p, v); });
  }
  void bytes(const void* data, std::size_t n) {
    const auto* b = static_cast<const std::uint8_t*>(data);
    buf_.insert(buf_.end(), b, b + n);
  }
  /// Length-prefixed (u16) string; truncated to 65535 bytes.
  void str(const std::string& s) {
    const std::size_t n = s.size() > 0xFFFF ? 0xFFFF : s.size();
    u16(static_cast<std::uint16_t>(n));
    bytes(s.data(), n);
  }
  std::vector<std::uint8_t>& data() { return buf_; }
  std::vector<std::uint8_t> take() { return std::move(buf_); }

 private:
  template <typename F>
  void grow(std::size_t n, F&& write) {
    const std::size_t off = buf_.size();
    buf_.resize(off + n);
    write(buf_.data() + off);
  }
  std::vector<std::uint8_t> buf_;
};

/// Bounds-checked reader. Every getter returns false instead of reading past the end.
class ByteReader {
 public:
  ByteReader(const std::uint8_t* data, std::size_t size) : p_(data), n_(size) {}
  bool u8(std::uint8_t& v) {
    return take(1, [&](const std::uint8_t* p) { v = get_u8(p); });
  }
  bool u16(std::uint16_t& v) {
    return take(2, [&](const std::uint8_t* p) { v = get_u16(p); });
  }
  bool u32(std::uint32_t& v) {
    return take(4, [&](const std::uint8_t* p) { v = get_u32(p); });
  }
  bool u64(std::uint64_t& v) {
    return take(8, [&](const std::uint8_t* p) { v = get_u64(p); });
  }
  bool f32(float& v) {
    return take(4, [&](const std::uint8_t* p) { v = get_f32(p); });
  }
  bool str(std::string& s) {
    std::uint16_t n = 0;
    if (!u16(n)) return false;
    return take(n, [&](const std::uint8_t* p) { s.assign(reinterpret_cast<const char*>(p), n); });
  }
  std::size_t remaining() const { return n_ - off_; }

 private:
  template <typename F>
  bool take(std::size_t n, F&& read) {
    if (n_ - off_ < n) return false;
    read(p_ + off_);
    off_ += n;
    return true;
  }
  const std::uint8_t* p_;
  std::size_t n_;
  std::size_t off_ = 0;
};

}  // namespace rtn
