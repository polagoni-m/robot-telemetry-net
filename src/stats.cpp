#include "rtn/stats.hpp"

#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numeric>

namespace rtn {

std::uint64_t mono_ns() {
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
}

LatencySummary LatencyRecorder::summary() const {
  LatencySummary s;
  s.count = samples_.size();
  if (samples_.empty()) return s;
  std::vector<std::uint64_t> v = samples_;
  std::sort(v.begin(), v.end());
  auto pct = [&](double p) {
    // Nearest-rank: smallest value with at least p% of samples <= it.
    // The epsilon keeps e.g. 99.9% of 1000 at rank 999 despite binary rounding.
    const double rank = std::ceil(p / 100.0 * static_cast<double>(v.size()) - 1e-9);
    const std::size_t idx = rank < 1 ? 0 : static_cast<std::size_t>(rank) - 1;
    return static_cast<double>(v[std::min(idx, v.size() - 1)]) / 1000.0;
  };
  const long double sum = std::accumulate(v.begin(), v.end(), 0.0L);
  s.min_us = static_cast<double>(v.front()) / 1000.0;
  s.max_us = static_cast<double>(v.back()) / 1000.0;
  s.mean_us = static_cast<double>(sum / static_cast<long double>(v.size())) / 1000.0;
  s.p50_us = pct(50);
  s.p90_us = pct(90);
  s.p99_us = pct(99);
  s.p999_us = pct(99.9);
  return s;
}

std::string to_json(const LatencySummary& s) {
  char buf[320];
  std::snprintf(buf, sizeof buf,
                "{\"count\":%zu,\"min_us\":%.2f,\"mean_us\":%.2f,\"p50_us\":%.2f,\"p90_us\":%.2f,"
                "\"p99_us\":%.2f,\"p999_us\":%.2f,\"max_us\":%.2f}",
                s.count, s.min_us, s.mean_us, s.p50_us, s.p90_us, s.p99_us, s.p999_us, s.max_us);
  return buf;
}

}  // namespace rtn
