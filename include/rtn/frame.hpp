// TCP command-channel framing.
//
// TCP is a byte stream, so message boundaries must be added by the application.
// Every message is a fixed 20-byte header followed by `payload_len` bytes:
//
//   off size field        notes
//   0   2    magic        0x5254 ("RT")
//   2   1    version      kProtocolVersion (1)
//   3   1    type         MsgType
//   4   2    flags        reserved for future use, sent as 0
//   6   2    reserved     must be 0
//   8   4    seq          per-connection, per-direction sequence number (wraps)
//   12  4    payload_len  bytes after the header, <= max_payload
//   16  4    crc32        CRC-32 over header bytes [0,16) and the payload
//
// All fields are big-endian. FrameDecoder is incremental: bytes may arrive in
// any split (one byte at a time is fine) and several frames may arrive in one
// read. The header is validated before any payload is buffered, so a peer
// cannot make the receiver allocate more than max_payload bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rtn {

constexpr std::uint16_t kFrameMagic = 0x5254;
constexpr std::uint8_t kProtocolVersion = 1;
constexpr std::size_t kFrameHeaderSize = 20;
constexpr std::size_t kDefaultMaxPayload = 1U << 20;  // 1 MiB

enum class MsgType : std::uint8_t {
  Hello = 1,         // client -> server: client id, name, UDP telemetry port
  HelloAck = 2,      // server -> client: server id, heartbeat interval
  Heartbeat = 3,     // either direction: u64 sender monotonic ns
  HeartbeatAck = 4,  // echo of the heartbeat payload
  Command = 5,       // client -> server: u16 command id + arguments
  CommandAck = 6,    // server -> client: u32 acked seq + u8 status
  EchoRequest = 7,   // benchmark: server replies with the same payload
  EchoReply = 8,
  Error = 9,  // u16 code + string, sent before the sender closes
  Bye = 10,   // graceful close notice
};

bool is_known_type(std::uint8_t t);
const char* to_string(MsgType t);

struct Frame {
  MsgType type = MsgType::Heartbeat;
  std::uint16_t flags = 0;
  std::uint32_t seq = 0;
  std::vector<std::uint8_t> payload;
};

/// Append one encoded frame to `out`.
void encode_frame_into(std::vector<std::uint8_t>& out, MsgType type, std::uint32_t seq,
                       const std::uint8_t* payload, std::size_t payload_len,
                       std::uint16_t flags = 0);

std::vector<std::uint8_t> encode_frame(MsgType type, std::uint32_t seq,
                                       const std::vector<std::uint8_t>& payload,
                                       std::uint16_t flags = 0);

enum class DecodeStatus { NeedMore, Frame, Error };

enum class DecodeError {
  None,
  BadMagic,
  BadVersion,
  BadReserved,
  UnknownType,
  PayloadTooLarge,
  BadCrc,
};

const char* to_string(DecodeError e);

class FrameDecoder {
 public:
  explicit FrameDecoder(std::size_t max_payload = kDefaultMaxPayload);

  /// Append received bytes. Ignored once the decoder is in the error state.
  void feed(const std::uint8_t* data, std::size_t n);

  /// Extract the next complete frame if there is one. After Error is returned
  /// the stream cannot be resynchronised and the connection should be closed.
  DecodeStatus next(Frame& out);

  DecodeError error() const { return error_; }
  std::size_t buffered() const { return buf_.size() - rd_; }
  void reset();

 private:
  DecodeStatus fail(DecodeError e);
  std::size_t max_payload_;
  std::vector<std::uint8_t> buf_;
  std::size_t rd_ = 0;
  DecodeError error_ = DecodeError::None;
};

}  // namespace rtn
