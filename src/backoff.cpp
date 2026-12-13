#include "rtn/backoff.hpp"

#include <algorithm>
#include <cmath>

namespace rtn {

Backoff::Backoff(BackoffConfig cfg) : cfg_(cfg), rng_(cfg.seed) {
  cfg_.jitter = std::clamp(cfg_.jitter, 0.0, 1.0);
  cfg_.multiplier = std::max(1.0, cfg_.multiplier);
  if (cfg_.max < cfg_.initial) cfg_.max = cfg_.initial;
}

std::chrono::milliseconds Backoff::ceiling(unsigned attempt) const {
  const double init = static_cast<double>(cfg_.initial.count());
  const double cap = static_cast<double>(cfg_.max.count());
  // Clamp the exponent so very long outages cannot overflow the double.
  const double c = init * std::pow(cfg_.multiplier, static_cast<double>(std::min(attempt, 64U)));
  return std::chrono::milliseconds(static_cast<std::int64_t>(std::min(c, cap)));
}

std::chrono::milliseconds Backoff::next() {
  const double c = static_cast<double>(ceiling(attempt_).count());
  if (attempt_ < 1000) ++attempt_;
  if (cfg_.jitter <= 0.0) return std::chrono::milliseconds(static_cast<std::int64_t>(c));
  std::uniform_real_distribution<double> u(c * (1.0 - cfg_.jitter), c);
  return std::chrono::milliseconds(static_cast<std::int64_t>(std::llround(u(rng_))));
}

}  // namespace rtn
