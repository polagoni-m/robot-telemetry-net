#include "rtn/seq.hpp"

#include <algorithm>

namespace rtn {

namespace {
// Start the unwrapped space well above zero so positions just before the first
// packet (a reordered start) are still representable.
constexpr std::uint64_t kOrigin = std::uint64_t{1} << 40;
}  // namespace

SeqTracker::SeqTracker(std::size_t window)
    : window_(std::max<std::size_t>(64, window)), bits_((window_ + 63) / 64, 0) {
  window_ = bits_.size() * 64;
}

void SeqTracker::reset() {
  std::fill(bits_.begin(), bits_.end(), 0);
  started_ = false;
  highest_seq_ = 0;
  highest_ = lowest_ = 0;
  s_ = SeqStats{};
}

bool SeqTracker::test(std::uint64_t pos) const {
  const std::uint64_t i = pos % window_;
  return ((bits_[i / 64] >> (i % 64)) & 1U) != 0;
}
void SeqTracker::set(std::uint64_t pos) {
  const std::uint64_t i = pos % window_;
  bits_[i / 64] |= (std::uint64_t{1} << (i % 64));
}
void SeqTracker::clear(std::uint64_t pos) {
  const std::uint64_t i = pos % window_;
  bits_[i / 64] &= ~(std::uint64_t{1} << (i % 64));
}

SeqTracker::Verdict SeqTracker::on_packet(std::uint32_t seq) {
  ++s_.received;
  if (!started_) {
    started_ = true;
    highest_seq_ = seq;
    highest_ = lowest_ = kOrigin + seq;
    set(highest_);
    ++s_.unique;
    return Verdict::First;
  }
  const std::int64_t d = seq_diff(seq, highest_seq_);
  if (d > 0) {
    const auto step = static_cast<std::uint64_t>(d);
    const std::uint64_t pos = highest_ + step;
    // Positions that slide into the window must start "unseen".
    if (step >= window_) {
      std::fill(bits_.begin(), bits_.end(), 0);
    } else {
      for (std::uint64_t p = highest_ + 1; p <= pos; ++p) clear(p);
    }
    set(pos);
    highest_ = pos;
    highest_seq_ = seq;
    ++s_.unique;
    if (step > 1) {
      ++s_.gaps;
      return Verdict::Gap;
    }
    return Verdict::InOrder;
  }
  if (d == 0) {
    ++s_.duplicates;
    return Verdict::Duplicate;
  }
  const auto back = static_cast<std::uint64_t>(-d);
  if (back >= window_) {
    ++s_.too_old;
    return Verdict::TooOld;
  }
  const std::uint64_t pos = highest_ - back;
  if (test(pos)) {
    ++s_.duplicates;
    return Verdict::Duplicate;
  }
  set(pos);
  ++s_.unique;
  ++s_.reordered;
  s_.max_reorder_distance = std::max(s_.max_reorder_distance, back);
  lowest_ = std::min(lowest_, pos);
  return Verdict::Reordered;
}

SeqStats SeqTracker::stats() const {
  SeqStats out = s_;
  if (started_) {
    out.expected = highest_ - lowest_ + 1;
    out.lost = out.expected > out.unique ? out.expected - out.unique : 0;
  }
  return out;
}

}  // namespace rtn
