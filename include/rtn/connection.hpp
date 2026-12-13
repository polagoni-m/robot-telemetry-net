// Buffered, non-blocking TCP connection: incremental frame decoding on the
// read side and a bounded send queue with partial-write handling on the
// write side. Owned and driven by one event-loop thread.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "rtn/frame.hpp"
#include "rtn/socket.hpp"

namespace rtn {

struct ConnLimits {
  std::size_t max_payload = kDefaultMaxPayload;
  /// Stop reading from the peer once this many bytes are queued for it...
  std::size_t send_high_watermark = 1U << 20;
  /// ...and resume once the queue drains below this.
  std::size_t send_low_watermark = 256U << 10;
  /// Absolute cap: enqueueing beyond this fails (the caller drops the peer).
  std::size_t send_hard_limit = 8U << 20;
  /// Max bytes read per readiness event, so one busy peer cannot starve others.
  std::size_t read_budget = 256U << 10;
};

enum class IoStatus {
  Ok,          // made progress or would block; connection is fine
  WouldBlock,  // flush: data remains queued (kernel buffer full)
  Eof,         // peer closed its write side
  Error,       // socket error; errno-style code in last_errno()
};

struct ConnCounters {
  std::uint64_t bytes_in = 0;
  std::uint64_t bytes_out = 0;
  std::uint64_t frames_in = 0;
  std::uint64_t frames_out = 0;
  std::uint64_t partial_writes = 0;  // write calls that sent less than requested
};

class Connection {
 public:
  Connection(Fd fd, ConnLimits limits);

  int fd() const { return fd_.get(); }
  void close() { fd_.reset(); }
  bool open() const { return fd_.valid(); }

  /// Read until EAGAIN, EOF or the read budget is used; bytes go to the decoder.
  IoStatus read_available();
  /// Next decoded frame, if any. Checks that sequence numbers increase by one.
  DecodeStatus next_frame(Frame& out);
  DecodeError decode_error() const { return decoder_.error(); }
  bool sequence_error() const { return seq_error_; }
  bool has_buffered_input() const { return decoder_.buffered() > 0; }

  /// Encode and queue a frame with the next tx sequence number.
  /// Returns false (and queues nothing) if the hard limit would be exceeded.
  bool send(MsgType type, const std::uint8_t* payload, std::size_t n);
  bool send(MsgType type, const std::vector<std::uint8_t>& payload) {
    return send(type, payload.data(), payload.size());
  }
  /// Queue already-encoded bytes (used by the client, which assigns seq itself).
  bool enqueue_raw(std::vector<std::uint8_t>&& bytes, std::uint64_t frames);

  /// Write as much of the queue as the kernel accepts (writev/sendmsg).
  IoStatus flush();

  std::size_t queued_bytes() const { return queued_; }
  bool wants_write() const { return queued_ > 0; }
  bool above_high_watermark() const { return queued_ >= limits_.send_high_watermark; }
  bool below_low_watermark() const { return queued_ <= limits_.send_low_watermark; }
  const ConnLimits& limits() const { return limits_; }
  const ConnCounters& counters() const { return counters_; }
  int last_errno() const { return last_errno_; }
  std::uint32_t tx_seq() const { return tx_seq_; }

 private:
  Fd fd_;
  ConnLimits limits_;
  FrameDecoder decoder_;
  std::deque<std::vector<std::uint8_t>> queue_;
  std::size_t front_off_ = 0;  // bytes of queue_.front() already written
  std::size_t queued_ = 0;
  std::uint32_t tx_seq_ = 0;
  std::uint32_t rx_seq_ = 0;
  bool seq_error_ = false;
  int last_errno_ = 0;
  ConnCounters counters_;
};

}  // namespace rtn
