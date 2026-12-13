// CRC-32 (IEEE 802.3, reflected polynomial 0xEDB88320), the same CRC used by
// Ethernet, zlib and PNG. Table-driven, one byte per step.
#pragma once

#include <cstddef>
#include <cstdint>

namespace rtn {

/// One-shot CRC-32 of a buffer. crc32("123456789") == 0xCBF43926.
std::uint32_t crc32(const void* data, std::size_t len);

/// Incremental form: start with crc = 0, feed chunks in order.
std::uint32_t crc32_update(std::uint32_t crc, const void* data, std::size_t len);

}  // namespace rtn
