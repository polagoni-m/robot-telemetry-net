#include <gtest/gtest.h>
#include <time.h>

#include "rtn/stats.hpp"

using namespace rtn;

TEST(Latency, NearestRankPercentiles) {
  LatencyRecorder r;
  for (std::uint64_t i = 1; i <= 1000; ++i) r.add_ns(i * 1000);  // 1..1000 us
  const auto s = r.summary();
  EXPECT_EQ(s.count, 1000U);
  EXPECT_DOUBLE_EQ(s.min_us, 1.0);
  EXPECT_DOUBLE_EQ(s.max_us, 1000.0);
  EXPECT_DOUBLE_EQ(s.p50_us, 500.0);
  EXPECT_DOUBLE_EQ(s.p90_us, 900.0);
  EXPECT_DOUBLE_EQ(s.p99_us, 990.0);
  EXPECT_DOUBLE_EQ(s.p999_us, 999.0);
  EXPECT_NEAR(s.mean_us, 500.5, 1e-9);
}

TEST(Latency, EmptyAndSingle) {
  LatencyRecorder r;
  EXPECT_EQ(r.summary().count, 0U);
  r.add_ns(2500);
  const auto s = r.summary();
  EXPECT_DOUBLE_EQ(s.p50_us, 2.5);
  EXPECT_DOUBLE_EQ(s.p999_us, 2.5);
}

TEST(Latency, MergeAndJson) {
  LatencyRecorder a;
  LatencyRecorder b;
  a.add_ns(1000);
  b.add_ns(3000);
  a.merge(b);
  EXPECT_EQ(a.count(), 2U);
  const std::string j = to_json(a.summary());
  EXPECT_NE(j.find("\"count\":2"), std::string::npos);
}

TEST(Clock, Monotonic) {
  const auto a = mono_ns();
  const auto b = mono_ns();
  EXPECT_LE(a, b);
}

TEST(Clock, ReadsTheRawMonotonicClock) {
  const auto raw = [] {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<std::uint64_t>(ts.tv_nsec);
  };
  const auto before = raw();
  const auto t = mono_ns();
  const auto after = raw();
  EXPECT_LE(before, t);
  EXPECT_LE(t, after);
}
