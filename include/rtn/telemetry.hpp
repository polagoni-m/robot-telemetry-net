// UDP telemetry and discovery datagrams.
//
// Telemetry packets are a fixed 64 bytes so that one sample is always exactly
// one datagram (far below any MTU, so never IP-fragmented). Layout, big-endian:
//
//   off size field       notes
//   0   2    magic       0x5455 ("TU")
//   2   1    version     1
//   3   1    kind        1 = telemetry, 2 = announce
//   4   4    source_id   sending robot id
//   8   4    seq         per-stream sequence number (wraps at 2^32)
//   12  4    reserved    0
//   16  8    t_send_ns   sender CLOCK_MONOTONIC in ns
//   24  16   x, y, z, yaw         f32 pose
//   40  12   vx, vy, wz           f32 twist
//   52  2    battery_mv
//   54  2    status      bit flags (bit0 = estop)
//   56  4    reserved    0
//   60  4    crc32       CRC-32 over bytes [0,60)
//
// Announce packets (multicast discovery) share the first 16 bytes and carry the
// TCP port, UDP port and a name in place of the sample; they are also 64 bytes.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace rtn {

constexpr std::uint16_t kTelemetryMagic = 0x5455;
constexpr std::uint8_t kTelemetryVersion = 1;
constexpr std::size_t kTelemetryPacketSize = 64;

enum class PacketKind : std::uint8_t { Telemetry = 1, Announce = 2 };

struct TelemetrySample {
  std::uint32_t source_id = 0;
  std::uint32_t seq = 0;
  std::uint64_t t_send_ns = 0;
  float x = 0, y = 0, z = 0, yaw = 0;
  float vx = 0, vy = 0, wz = 0;
  std::uint16_t battery_mv = 0;
  std::uint16_t status = 0;
};

struct Announce {
  std::uint32_t source_id = 0;
  std::uint32_t seq = 0;
  std::uint16_t tcp_port = 0;
  std::uint16_t udp_port = 0;
  std::string name;  // up to 32 bytes on the wire
};

using Packet = std::array<std::uint8_t, kTelemetryPacketSize>;

Packet encode_telemetry(const TelemetrySample& s);
Packet encode_announce(const Announce& a);

enum class PacketError { None, Size, Magic, Version, Kind, Crc };

/// Peek at the kind of a datagram after validating size, magic, version and CRC.
PacketError validate_packet(const std::uint8_t* data, std::size_t n, PacketKind* kind);

std::optional<TelemetrySample> decode_telemetry(const std::uint8_t* data, std::size_t n,
                                                PacketError* err = nullptr);
std::optional<Announce> decode_announce(const std::uint8_t* data, std::size_t n,
                                        PacketError* err = nullptr);

}  // namespace rtn
