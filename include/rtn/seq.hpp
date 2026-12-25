// Sequence-number arithmetic and receiver-side loss/reorder/duplicate tracking.
//
// Sequence numbers are 32-bit and wrap. Comparisons use serial-number
// arithmetic (RFC 1982): a is "before" b when the forward distance from a to b
// is in (0, 2^31). The tracker unwraps every seq into a 64-bit position
// relative to the highest seq seen, so the counters stay correct across
// 0xFFFFFFFF -> 0.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace rtn {

/// Signed distance a - b in the 32-bit sequence space, in [-2^31, 2^31).
inline std::int64_t seq_diff(std::uint32_t a, std::uint32_t b) {
  const std::uint32_t d = a - b;  // modular
  return d < 0x80000000U ? static_cast<std::int64_t>(d)
                         : static_cast<std::int64_t>(d) - (std::int64_t{1} << 32);
}

/// True when a comes strictly before b (wrap-aware).
inline bool seq_less(std::uint32_t a, std::uint32_t b) {
  return seq_diff(a, b) < 0;
}

struct SeqStats {
  std::uint64_t received = 0;    // every packet handed to on_packet
  std::uint64_t unique = 0;      // distinct sequence numbers accepted
  std::uint64_t duplicates = 0;  // seen before (inside the window)
  std::uint64_t reordered = 0;   // arrived after a higher seq had already arrived
  std::uint64_t too_old = 0;     // older than the window; cannot tell late from duplicate
  std::uint64_t gaps = 0;        // number of jumps forward by more than one
  std::uint64_t max_reorder_distance = 0;
  std::uint64_t restarts = 0;       // sender restarts (sessions after the first one)
  std::uint64_t other_session = 0;  // not from the current session: ignored (see StreamTracker)
  std::uint64_t expected = 0;       // highest - lowest + 1, summed over the sessions
  std::uint64_t lost = 0;           // expected - unique (packets never seen)
  double loss_ratio() const {
    return expected == 0 ? 0.0 : static_cast<double>(lost) / static_cast<double>(expected);
  }
};

class SeqTracker {
 public:
  enum class Verdict { First, InOrder, Gap, Reordered, Duplicate, TooOld, OtherSession };

  explicit SeqTracker(std::size_t window = 4096);

  Verdict on_packet(std::uint32_t seq);
  /// The sender started again: the next packet is the First of a new session.
  /// Counters carry on, and the jump in sequence numbers is not counted as loss.
  void begin_session();
  /// Count a packet that belongs to another session; no other effect.
  Verdict count_other_session();
  SeqStats stats() const;
  void reset();

 private:
  bool test(std::uint64_t pos) const;
  void set(std::uint64_t pos);
  void clear(std::uint64_t pos);

  std::size_t window_;
  std::vector<std::uint64_t> bits_;
  bool started_ = false;
  std::uint32_t highest_seq_ = 0;
  std::uint64_t highest_ = 0;          // unwrapped position of highest_seq_
  std::uint64_t lowest_ = 0;           // unwrapped position of the lowest accepted seq
  std::uint64_t closed_expected_ = 0;  // expected packets of the finished sessions
  SeqStats s_;
};

/// SeqTracker for a stream whose sender may restart and count from 0 again.
///
/// Uses the send timestamp that every packet carries, so the packet format needs
/// no session field. Inside one session a higher seq never has an earlier send
/// time. The sender's monotonic clock keeps running when only its process
/// restarts, which gives, relative to the newest packet:
///   seq not higher, sent later    -> the sender restarted: new session
///   seq higher, sent earlier      -> late packet of the previous session: ignored
///   both higher / both not higher -> SeqTracker decides (new, late or duplicate)
/// If the sender's machine rebooted, its clock restarted as well and send times
/// jump against the local clock by more than kMaxDelayNs. One such packet
/// proves nothing, so the tracker switches after kConfirmPackets of them in
/// rising order with no newer packet of the current session in between.
/// A burst of old packets that arrives more than kMaxDelayNs late can pass this
/// test; the live packets then take over again after kConfirmPackets.
///
/// Not detected: a restart whose first received seq is already above the
/// previous session's highest. Samples still advance; the jump counts as a gap.
class StreamTracker {
 public:
  using Verdict = SeqTracker::Verdict;
  static constexpr std::int64_t kMaxDelayNs = 5'000'000'000;
  static constexpr int kConfirmPackets = 3;

  /// t_send_ns: sender's monotonic clock; now_ns: receiver's monotonic clock.
  Verdict on_packet(std::uint32_t seq, std::uint64_t t_send_ns, std::uint64_t now_ns);
  /// True when the verdict means "newer than everything before it".
  static bool is_newest(Verdict v) {
    return v == Verdict::First || v == Verdict::InOrder || v == Verdict::Gap;
  }
  SeqStats stats() const { return tracker_.stats(); }

 private:
  struct Stamp {
    std::uint32_t seq = 0;
    std::uint64_t t_send = 0;
  };
  Verdict start_session(const Stamp& p, std::uint64_t now_ns);

  SeqTracker tracker_;
  bool started_ = false;
  Stamp first_;                       // first packet of the current session
  Stamp newest_;                      // highest seq of the current session
  std::uint64_t newest_arrival_ = 0;  // local time when newest_ arrived
  std::uint64_t previous_end_ = 0;    // newest send time of the previous session (same clock), or 0
  Stamp held_;                        // last packet with a jumped clock
  int held_count_ = 0;
};

}  // namespace rtn
