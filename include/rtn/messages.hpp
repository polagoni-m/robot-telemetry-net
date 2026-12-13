// Typed payloads carried inside TCP frames. Each struct has an explicit
// big-endian encode/decode; decode returns false on short or trailing input.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "rtn/byte_order.hpp"

namespace rtn {

struct Hello {
  std::uint32_t client_id = 0;
  std::uint16_t udp_port = 0;  // 0 = no telemetry subscription
  std::string name;

  std::vector<std::uint8_t> encode() const {
    ByteWriter w;
    w.u32(client_id);
    w.u16(udp_port);
    w.str(name);
    return w.take();
  }
  bool decode(const std::vector<std::uint8_t>& b) {
    ByteReader r(b.data(), b.size());
    return r.u32(client_id) && r.u16(udp_port) && r.str(name) && r.remaining() == 0;
  }
};

struct HelloAck {
  std::uint32_t server_id = 0;
  std::uint32_t heartbeat_interval_ms = 0;
  std::uint32_t idle_timeout_ms = 0;
  std::string name;

  std::vector<std::uint8_t> encode() const {
    ByteWriter w;
    w.u32(server_id);
    w.u32(heartbeat_interval_ms);
    w.u32(idle_timeout_ms);
    w.str(name);
    return w.take();
  }
  bool decode(const std::vector<std::uint8_t>& b) {
    ByteReader r(b.data(), b.size());
    return r.u32(server_id) && r.u32(heartbeat_interval_ms) && r.u32(idle_timeout_ms) &&
           r.str(name) && r.remaining() == 0;
  }
};

enum class CommandId : std::uint16_t {
  SetVelocity = 1,       // f32 vx [m/s], f32 wz [rad/s]
  SetTelemetryRate = 2,  // u32 rate [Hz]
  EStop = 3,             // no arguments
};

enum class CommandStatus : std::uint8_t { Ok = 0, UnknownCommand = 1, BadArguments = 2 };

struct Command {
  CommandId id = CommandId::EStop;
  std::vector<std::uint8_t> args;

  std::vector<std::uint8_t> encode() const {
    ByteWriter w;
    w.u16(static_cast<std::uint16_t>(id));
    w.bytes(args.data(), args.size());
    return w.take();
  }
  bool decode(const std::vector<std::uint8_t>& b) {
    ByteReader r(b.data(), b.size());
    std::uint16_t raw = 0;
    if (!r.u16(raw)) return false;
    id = static_cast<CommandId>(raw);
    args.assign(b.begin() + 2, b.end());
    return true;
  }
  static Command set_velocity(float vx, float wz) {
    ByteWriter w;
    w.f32(vx);
    w.f32(wz);
    return Command{CommandId::SetVelocity, w.take()};
  }
  static Command set_rate(std::uint32_t hz) {
    ByteWriter w;
    w.u32(hz);
    return Command{CommandId::SetTelemetryRate, w.take()};
  }
};

struct CommandAck {
  std::uint32_t acked_seq = 0;
  CommandStatus status = CommandStatus::Ok;

  std::vector<std::uint8_t> encode() const {
    ByteWriter w;
    w.u32(acked_seq);
    w.u8(static_cast<std::uint8_t>(status));
    return w.take();
  }
  bool decode(const std::vector<std::uint8_t>& b) {
    ByteReader r(b.data(), b.size());
    std::uint8_t s = 0;
    if (!(r.u32(acked_seq) && r.u8(s) && r.remaining() == 0)) return false;
    status = static_cast<CommandStatus>(s);
    return true;
  }
};

enum class ErrorCode : std::uint16_t {
  ProtocolError = 1,  // framing failure (bad magic/crc/length...)
  SequenceError = 2,  // seq did not increase by exactly one
  BadHandshake = 3,   // first frame was not a valid HELLO
  Overloaded = 4,     // send queue limit exceeded
  Timeout = 5,
};

struct ErrorMsg {
  ErrorCode code = ErrorCode::ProtocolError;
  std::string text;

  std::vector<std::uint8_t> encode() const {
    ByteWriter w;
    w.u16(static_cast<std::uint16_t>(code));
    w.str(text);
    return w.take();
  }
  bool decode(const std::vector<std::uint8_t>& b) {
    ByteReader r(b.data(), b.size());
    std::uint16_t c = 0;
    if (!(r.u16(c) && r.str(text))) return false;
    code = static_cast<ErrorCode>(c);
    return true;
  }
};

}  // namespace rtn
