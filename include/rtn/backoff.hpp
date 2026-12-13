// Exponential reconnect backoff with jitter.
//
// Attempt k (0-based) has a ceiling c_k = min(max, initial * multiplier^k).
// The returned delay is drawn uniformly from [c_k * (1 - jitter), c_k], so
// jitter = 0 is a fixed schedule and jitter = 1 is "full jitter". Jitter keeps
// a fleet of clients that lost the same server from reconnecting in lockstep
// (thundering herd). The RNG is seeded explicitly so schedules are testable.
#pragma once

#include <chrono>
#include <cstdint>
#include <random>

namespace rtn {

struct BackoffConfig {
  std::chrono::milliseconds initial{100};
  std::chrono::milliseconds max{5000};
  double multiplier = 2.0;
  double jitter = 0.5;  // fraction of the ceiling that is randomised, [0, 1]
  std::uint64_t seed = 0x5254'4E45'54ULL;
};

class Backoff {
 public:
  explicit Backoff(BackoffConfig cfg = {});

  /// Ceiling for attempt k, before jitter.
  std::chrono::milliseconds ceiling(unsigned attempt) const;

  /// Delay before the next attempt; advances the attempt counter.
  std::chrono::milliseconds next();

  /// Call after a successful connection.
  void reset() { attempt_ = 0; }
  unsigned attempts() const { return attempt_; }
  const BackoffConfig& config() const { return cfg_; }

 private:
  BackoffConfig cfg_;
  unsigned attempt_ = 0;
  std::mt19937_64 rng_;
};

}  // namespace rtn
