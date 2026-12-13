#include "rtn/frame.hpp"

#include <algorithm>

#include "rtn/byte_order.hpp"
#include "rtn/crc32.hpp"

namespace rtn {

bool is_known_type(std::uint8_t t) {
  return t >= static_cast<std::uint8_t>(MsgType::Hello) && t <= static_cast<std::uint8_t>(MsgType::Bye);
}

const char* to_string(MsgType t) {
  switch (t) {
    case MsgType::Hello:
      return "HELLO";
    case MsgType::HelloAck:
      return "HELLO_ACK";
    case MsgType::Heartbeat:
      return "HEARTBEAT";
    case MsgType::HeartbeatAck:
      return "HEARTBEAT_ACK";
    case MsgType::Command:
      return "COMMAND";
    case MsgType::CommandAck:
      return "COMMAND_ACK";
    case MsgType::EchoRequest:
      return "ECHO_REQUEST";
    case MsgType::EchoReply:
      return "ECHO_REPLY";
    case MsgType::Error:
      return "ERROR";
    case MsgType::Bye:
      return "BYE";
  }
  return "UNKNOWN";
}

const char* to_string(DecodeError e) {
  switch (e) {
    case DecodeError::None:
      return "none";
    case DecodeError::BadMagic:
      return "bad magic";
    case DecodeError::BadVersion:
      return "unsupported version";
    case DecodeError::BadReserved:
      return "reserved field not zero";
    case DecodeError::UnknownType:
      return "unknown message type";
    case DecodeError::PayloadTooLarge:
      return "payload too large";
    case DecodeError::BadCrc:
      return "crc mismatch";
  }
  return "?";
}

void encode_frame_into(std::vector<std::uint8_t>& out, MsgType type, std::uint32_t seq,
                       const std::uint8_t* payload, std::size_t payload_len, std::uint16_t flags) {
  const std::size_t off = out.size();
  out.resize(off + kFrameHeaderSize + payload_len);
  std::uint8_t* h = out.data() + off;
  put_u16(h + 0, kFrameMagic);
  put_u8(h + 2, kProtocolVersion);
  put_u8(h + 3, static_cast<std::uint8_t>(type));
  put_u16(h + 4, flags);
  put_u16(h + 6, 0);
  put_u32(h + 8, seq);
  put_u32(h + 12, static_cast<std::uint32_t>(payload_len));
  if (payload_len > 0) std::copy(payload, payload + payload_len, h + kFrameHeaderSize);
  std::uint32_t crc = crc32_update(0, h, 16);
  crc = crc32_update(crc, h + kFrameHeaderSize, payload_len);
  put_u32(h + 16, crc);
}

std::vector<std::uint8_t> encode_frame(MsgType type, std::uint32_t seq,
                                       const std::vector<std::uint8_t>& payload, std::uint16_t flags) {
  std::vector<std::uint8_t> out;
  out.reserve(kFrameHeaderSize + payload.size());
  encode_frame_into(out, type, seq, payload.data(), payload.size(), flags);
  return out;
}

FrameDecoder::FrameDecoder(std::size_t max_payload) : max_payload_(max_payload) {}

void FrameDecoder::reset() {
  buf_.clear();
  rd_ = 0;
  error_ = DecodeError::None;
}

void FrameDecoder::feed(const std::uint8_t* data, std::size_t n) {
  if (error_ != DecodeError::None || n == 0) return;
  // Compact consumed bytes once they dominate the buffer, so a long-lived
  // connection does not grow the vector without bound.
  if (rd_ > 0 && (rd_ >= buf_.size() / 2 || rd_ > 64 * 1024)) {
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(rd_));
    rd_ = 0;
  }
  buf_.insert(buf_.end(), data, data + n);
}

DecodeStatus FrameDecoder::fail(DecodeError e) {
  error_ = e;
  buf_.clear();
  rd_ = 0;
  return DecodeStatus::Error;
}

DecodeStatus FrameDecoder::next(Frame& out) {
  if (error_ != DecodeError::None) return DecodeStatus::Error;
  const std::size_t avail = buf_.size() - rd_;
  if (avail < kFrameHeaderSize) {
    // Reject a bad magic as early as possible (first two bytes).
    if (avail >= 2 && get_u16(buf_.data() + rd_) != kFrameMagic) return fail(DecodeError::BadMagic);
    return DecodeStatus::NeedMore;
  }
  const std::uint8_t* h = buf_.data() + rd_;
  if (get_u16(h) != kFrameMagic) return fail(DecodeError::BadMagic);
  if (get_u8(h + 2) != kProtocolVersion) return fail(DecodeError::BadVersion);
  if (!is_known_type(get_u8(h + 3))) return fail(DecodeError::UnknownType);
  if (get_u16(h + 6) != 0) return fail(DecodeError::BadReserved);
  const std::uint32_t len = get_u32(h + 12);
  if (len > max_payload_) return fail(DecodeError::PayloadTooLarge);
  if (avail < kFrameHeaderSize + len) return DecodeStatus::NeedMore;

  std::uint32_t crc = crc32_update(0, h, 16);
  crc = crc32_update(crc, h + kFrameHeaderSize, len);
  if (crc != get_u32(h + 16)) return fail(DecodeError::BadCrc);

  out.type = static_cast<MsgType>(get_u8(h + 3));
  out.flags = get_u16(h + 4);
  out.seq = get_u32(h + 8);
  out.payload.assign(h + kFrameHeaderSize, h + kFrameHeaderSize + len);
  rd_ += kFrameHeaderSize + len;
  if (rd_ == buf_.size()) {
    buf_.clear();
    rd_ = 0;
  }
  return DecodeStatus::Frame;
}

}  // namespace rtn
