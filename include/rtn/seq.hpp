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
  std::uint64_t expected = 0;  // highest - lowest + 1
  std::uint64_t lost = 0;      // expected - unique (packets never seen)
  double loss_ratio() const {
    return expected == 0 ? 0.0 : static_cast<double>(lost) / static_cast<double>(expected);
  }
};

class SeqTracker {
 public:
  enum class Verdict { First, InOrder, Gap, Reordered, Duplicate, TooOld };

  explicit SeqTracker(std::size_t window = 4096);

  Verdict on_packet(std::uint32_t seq);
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
  std::uint64_t highest_ = 0;  // unwrapped position of highest_seq_
  std::uint64_t lowest_ = 0;   // unwrapped position of the lowest accepted seq
  SeqStats s_;
};

}  // namespace rtn
