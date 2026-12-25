// Clocks and latency summaries.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rtn {

/// CLOCK_MONOTONIC_RAW in nanoseconds: not slewed by time synchronisation, which
/// can make CLOCK_MONOTONIC run off by several percent (seen under WSL 2).
/// Comparable across processes and network namespaces on the same host (one
/// kernel clock), not across hosts.
std::uint64_t mono_ns();

struct LatencySummary {
  std::size_t count = 0;
  double min_us = 0, mean_us = 0, p50_us = 0, p90_us = 0, p99_us = 0, p999_us = 0, max_us = 0;
};

/// Stores every sample (ns). Fine for benchmark runs of a few million samples.
class LatencyRecorder {
 public:
  void reserve(std::size_t n) { samples_.reserve(n); }
  void add_ns(std::uint64_t ns) { samples_.push_back(ns); }
  void merge(const LatencyRecorder& o) {
    samples_.insert(samples_.end(), o.samples_.begin(), o.samples_.end());
  }
  std::size_t count() const { return samples_.size(); }
  void clear() { samples_.clear(); }
  /// Nearest-rank percentiles; sorts a copy.
  LatencySummary summary() const;

 private:
  std::vector<std::uint64_t> samples_;
};

std::string to_json(const LatencySummary& s);

}  // namespace rtn
