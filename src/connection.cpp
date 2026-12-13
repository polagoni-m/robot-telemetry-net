#include "rtn/connection.hpp"

#include <sys/socket.h>
#include <sys/uio.h>

#include <algorithm>
#include <cerrno>

namespace rtn {
namespace {
constexpr std::size_t kCoalesceLimit = 64U << 10;  // append small frames to the tail chunk
constexpr int kMaxIov = 64;
}  // namespace

Connection::Connection(Fd fd, ConnLimits limits)
    : fd_(std::move(fd)), limits_(limits), decoder_(limits.max_payload) {}

IoStatus Connection::read_available() {
  std::uint8_t buf[64 * 1024];
  std::size_t total = 0;
  while (total < limits_.read_budget) {
    const ssize_t n = ::recv(fd_.get(), buf, sizeof buf, 0);
    if (n > 0) {
      decoder_.feed(buf, static_cast<std::size_t>(n));
      total += static_cast<std::size_t>(n);
      counters_.bytes_in += static_cast<std::uint64_t>(n);
      continue;
    }
    if (n == 0) return IoStatus::Eof;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return IoStatus::Ok;
    last_errno_ = errno;
    return IoStatus::Error;
  }
  return IoStatus::Ok;
}

DecodeStatus Connection::next_frame(Frame& out) {
  if (seq_error_) return DecodeStatus::Error;
  const DecodeStatus st = decoder_.next(out);
  if (st != DecodeStatus::Frame) return st;
  // TCP already guarantees order and no duplication; a sequence mismatch
  // therefore means a peer bug (or a forged/garbled stream), not the network.
  if (out.seq != rx_seq_) {
    seq_error_ = true;
    return DecodeStatus::Error;
  }
  ++rx_seq_;
  ++counters_.frames_in;
  return st;
}

bool Connection::send(MsgType type, const std::uint8_t* payload, std::size_t n) {
  const std::size_t frame_size = kFrameHeaderSize + n;
  if (queued_ + frame_size > limits_.send_hard_limit) return false;
  if (queue_.empty() || queue_.back().size() + frame_size > kCoalesceLimit) {
    queue_.emplace_back();
    queue_.back().reserve(std::max(frame_size, std::size_t{4096}));
  }
  encode_frame_into(queue_.back(), type, tx_seq_++, payload, n);
  queued_ += frame_size;
  ++counters_.frames_out;
  return true;
}

bool Connection::enqueue_raw(std::vector<std::uint8_t>&& bytes, std::uint64_t frames) {
  if (bytes.empty()) return true;
  if (queued_ + bytes.size() > limits_.send_hard_limit) return false;
  queued_ += bytes.size();
  counters_.frames_out += frames;
  queue_.push_back(std::move(bytes));
  return true;
}

IoStatus Connection::flush() {
  while (!queue_.empty()) {
    iovec iov[kMaxIov];
    int cnt = 0;
    std::size_t want = 0;
    for (auto it = queue_.begin(); it != queue_.end() && cnt < kMaxIov; ++it, ++cnt) {
      const std::size_t off = (cnt == 0) ? front_off_ : 0;
      iov[cnt].iov_base = it->data() + off;
      iov[cnt].iov_len = it->size() - off;
      want += iov[cnt].iov_len;
    }
    msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = static_cast<std::size_t>(cnt);
    // MSG_NOSIGNAL: a peer that vanished yields EPIPE instead of killing us with SIGPIPE.
    const ssize_t n = ::sendmsg(fd_.get(), &msg, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return IoStatus::WouldBlock;
      last_errno_ = errno;
      return IoStatus::Error;
    }
    auto left = static_cast<std::size_t>(n);
    counters_.bytes_out += left;
    queued_ -= left;
    if (left < want) ++counters_.partial_writes;
    // Pop fully written chunks; remember the offset into a partially written one.
    while (left > 0) {
      const std::size_t rem = queue_.front().size() - front_off_;
      if (left >= rem) {
        left -= rem;
        queue_.pop_front();
        front_off_ = 0;
      } else {
        front_off_ += left;
        left = 0;
      }
    }
    if (static_cast<std::size_t>(n) < want) return IoStatus::WouldBlock;
  }
  return IoStatus::Ok;
}

}  // namespace rtn
