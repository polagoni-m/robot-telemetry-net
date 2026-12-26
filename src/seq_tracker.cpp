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
  closed_expected_ = 0;
  s_ = SeqStats{};
}

void SeqTracker::begin_session() {
  if (!started_) return;
  closed_expected_ += highest_ - lowest_ + 1;
  std::fill(bits_.begin(), bits_.end(), 0);
  started_ = false;
  ++s_.restarts;
}

SeqTracker::Verdict SeqTracker::count_other_session() {
  ++s_.received;
  ++s_.other_session;
  return Verdict::OtherSession;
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
  out.expected = closed_expected_ + (started_ ? highest_ - lowest_ + 1 : 0);
  out.lost = out.expected > out.unique ? out.expected - out.unique : 0;
  return out;
}

StreamTracker::Verdict StreamTracker::start_session(const Stamp& p, std::uint64_t now_ns) {
  if (started_) tracker_.begin_session();
  started_ = true;
  first_ = newest_ = p;
  newest_arrival_ = now_ns;
  held_count_ = 0;
  return tracker_.on_packet(p.seq);
}

StreamTracker::Verdict StreamTracker::on_packet(std::uint32_t seq, std::uint64_t t_send_ns,
                                                std::uint64_t now_ns) {
  const Stamp p{seq, t_send_ns};
  if (!started_) return start_session(p, now_ns);
  const bool ahead = seq_less(newest_.seq, seq);

  // How much later (> 0) or earlier (< 0) than the newest packet this one
  // arrived, relative to its send time. Modular arithmetic, so any clock works.
  const auto shift = static_cast<std::int64_t>((now_ns - newest_arrival_) - (t_send_ns - newest_.t_send));
  if (shift < -kMaxDelayNs || (t_send_ns < newest_.t_send && shift > kMaxDelayNs)) {
    // A copy or a slightly late neighbour of the packets that are being counted
    // (not higher in seq, sent no later and at most kMaxDelayNs earlier): no
    // evidence either way, so the count neither advances nor starts again.
    const auto behind = static_cast<std::int64_t>(held_.t_send - t_send_ns);
    if (held_count_ > 0 && !seq_less(held_.seq, seq) && behind >= 0 && behind < kMaxDelayNs) {
      return tracker_.count_other_session();
    }
    const bool rising = held_count_ > 0 && seq_less(held_.seq, seq) && t_send_ns > held_.t_send;
    held_count_ = rising ? held_count_ + 1 : 1;
    held_ = p;
    if (held_count_ < kConfirmPackets) return tracker_.count_other_session();
    if (!ahead || t_send_ns < newest_.t_send) {
      previous_end_ = 0;  // another clock: not comparable with the new send times
      return start_session(p, now_ns);
    }
    // Later in both seq and send time: the same session after the local clock
    // stood still (receiver suspended). Carry on below.
  } else if (!ahead && t_send_ns > newest_.t_send) {
    previous_end_ = newest_.t_send;
    return start_session(p, now_ns);
  }

  const bool before_session = (previous_end_ != 0 && t_send_ns <= previous_end_) ||
                              (t_send_ns < first_.t_send && !seq_less(seq, first_.seq));
  if ((ahead && t_send_ns < newest_.t_send) || before_session) return tracker_.count_other_session();
  if (ahead) {
    newest_ = p;
    newest_arrival_ = now_ns;
    held_count_ = 0;
  }
  return tracker_.on_packet(seq);
}

}  // namespace rtn
