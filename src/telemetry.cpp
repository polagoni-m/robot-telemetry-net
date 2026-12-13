#include "rtn/telemetry.hpp"

#include <algorithm>

#include "rtn/byte_order.hpp"
#include "rtn/crc32.hpp"

namespace rtn {
namespace {

constexpr std::size_t kCrcOffset = 60;
constexpr std::size_t kNameOffset = 24;
constexpr std::size_t kNameMax = 32;

void put_common(std::uint8_t* p, PacketKind kind, std::uint32_t source, std::uint32_t seq) {
  put_u16(p + 0, kTelemetryMagic);
  put_u8(p + 2, kTelemetryVersion);
  put_u8(p + 3, static_cast<std::uint8_t>(kind));
  put_u32(p + 4, source);
  put_u32(p + 8, seq);
  put_u32(p + 12, 0);
}

void seal(Packet& p) { put_u32(p.data() + kCrcOffset, crc32(p.data(), kCrcOffset)); }

}  // namespace

Packet encode_telemetry(const TelemetrySample& s) {
  Packet p{};
  std::uint8_t* b = p.data();
  put_common(b, PacketKind::Telemetry, s.source_id, s.seq);
  put_u64(b + 16, s.t_send_ns);
  put_f32(b + 24, s.x);
  put_f32(b + 28, s.y);
  put_f32(b + 32, s.z);
  put_f32(b + 36, s.yaw);
  put_f32(b + 40, s.vx);
  put_f32(b + 44, s.vy);
  put_f32(b + 48, s.wz);
  put_u16(b + 52, s.battery_mv);
  put_u16(b + 54, s.status);
  put_u32(b + 56, 0);
  seal(p);
  return p;
}

Packet encode_announce(const Announce& a) {
  Packet p{};
  std::uint8_t* b = p.data();
  put_common(b, PacketKind::Announce, a.source_id, a.seq);
  put_u16(b + 16, a.tcp_port);
  put_u16(b + 18, a.udp_port);
  put_u32(b + 20, 0);
  const std::size_t n = std::min(a.name.size(), kNameMax);
  std::copy(a.name.begin(), a.name.begin() + static_cast<std::ptrdiff_t>(n), b + kNameOffset);
  seal(p);
  return p;
}

PacketError validate_packet(const std::uint8_t* data, std::size_t n, PacketKind* kind) {
  if (n != kTelemetryPacketSize) return PacketError::Size;
  if (get_u16(data) != kTelemetryMagic) return PacketError::Magic;
  if (get_u8(data + 2) != kTelemetryVersion) return PacketError::Version;
  const std::uint8_t k = get_u8(data + 3);
  if (k != static_cast<std::uint8_t>(PacketKind::Telemetry) &&
      k != static_cast<std::uint8_t>(PacketKind::Announce))
    return PacketError::Kind;
  if (crc32(data, kCrcOffset) != get_u32(data + kCrcOffset)) return PacketError::Crc;
  if (kind != nullptr) *kind = static_cast<PacketKind>(k);
  return PacketError::None;
}

std::optional<TelemetrySample> decode_telemetry(const std::uint8_t* b, std::size_t n,
                                                PacketError* err) {
  PacketKind kind{};
  PacketError e = validate_packet(b, n, &kind);
  if (e == PacketError::None && kind != PacketKind::Telemetry) e = PacketError::Kind;
  if (err != nullptr) *err = e;
  if (e != PacketError::None) return std::nullopt;
  TelemetrySample s;
  s.source_id = get_u32(b + 4);
  s.seq = get_u32(b + 8);
  s.t_send_ns = get_u64(b + 16);
  s.x = get_f32(b + 24);
  s.y = get_f32(b + 28);
  s.z = get_f32(b + 32);
  s.yaw = get_f32(b + 36);
  s.vx = get_f32(b + 40);
  s.vy = get_f32(b + 44);
  s.wz = get_f32(b + 48);
  s.battery_mv = get_u16(b + 52);
  s.status = get_u16(b + 54);
  return s;
}

std::optional<Announce> decode_announce(const std::uint8_t* b, std::size_t n, PacketError* err) {
  PacketKind kind{};
  PacketError e = validate_packet(b, n, &kind);
  if (e == PacketError::None && kind != PacketKind::Announce) e = PacketError::Kind;
  if (err != nullptr) *err = e;
  if (e != PacketError::None) return std::nullopt;
  Announce a;
  a.source_id = get_u32(b + 4);
  a.seq = get_u32(b + 8);
  a.tcp_port = get_u16(b + 16);
  a.udp_port = get_u16(b + 18);
  const auto* name = b + kNameOffset;
  std::size_t len = 0;
  while (len < kNameMax && name[len] != 0) ++len;
  a.name.assign(reinterpret_cast<const char*>(name), len);
  return a;
}

}  // namespace rtn
