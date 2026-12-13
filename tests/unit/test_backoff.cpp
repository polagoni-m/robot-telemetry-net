#include <gtest/gtest.h>

#include <set>

#include "rtn/backoff.hpp"

using namespace rtn;
using std::chrono::milliseconds;

TEST(Backoff, NoJitterIsExactDoublingUpToCap) {
  BackoffConfig c;
  c.initial = milliseconds(100);
  c.max = milliseconds(1000);
  c.multiplier = 2.0;
  c.jitter = 0.0;
  Backoff b(c);
  const long expect[] = {100, 200, 400, 800, 1000, 1000, 1000};
  for (long e : expect) EXPECT_EQ(b.next().count(), e);
  EXPECT_EQ(b.attempts(), 7U);
}

TEST(Backoff, ResetStartsOver) {
  BackoffConfig c;
  c.jitter = 0.0;
  Backoff b(c);
  b.next();
  b.next();
  b.next();
  b.reset();
  EXPECT_EQ(b.attempts(), 0U);
  EXPECT_EQ(b.next(), c.initial);
}

TEST(Backoff, JitterStaysWithinBoundsAndVaries) {
  BackoffConfig c;
  c.initial = milliseconds(100);
  c.max = milliseconds(5000);
  c.jitter = 0.5;
  Backoff b(c);
  std::set<long> seen;
  for (unsigned k = 0; k < 12; ++k) {
    const double ceiling = static_cast<double>(b.ceiling(k).count());
    const long d = b.next().count();
    EXPECT_GE(d, static_cast<long>(ceiling * 0.5) - 1) << k;
    EXPECT_LE(d, static_cast<long>(ceiling)) << k;
    seen.insert(d);
  }
  EXPECT_GT(seen.size(), 6U);  // not a fixed schedule
}

TEST(Backoff, SameSeedSameScheduleDifferentSeedDiffers) {
  BackoffConfig c;
  c.jitter = 1.0;
  Backoff a(c);
  Backoff b(c);
  c.seed = 99;
  Backoff other(c);
  bool differs = false;
  for (int i = 0; i < 10; ++i) {
    const auto x = a.next();
    EXPECT_EQ(x, b.next());
    differs |= (x != other.next());
  }
  EXPECT_TRUE(differs);
}

TEST(Backoff, CeilingNeverOverflows) {
  BackoffConfig c;
  c.initial = milliseconds(50);
  c.max = milliseconds(30000);
  Backoff b(c);
  EXPECT_EQ(b.ceiling(10000).count(), 30000);
  for (int i = 0; i < 5000; ++i) EXPECT_LE(b.next().count(), 30000);
}

TEST(Backoff, SanitisesConfig) {
  BackoffConfig c;
  c.initial = milliseconds(500);
  c.max = milliseconds(100);  // smaller than initial
  c.multiplier = 0.5;         // would shrink
  c.jitter = 3.0;             // > 1
  Backoff b(c);
  EXPECT_EQ(b.config().max.count(), 500);
  EXPECT_EQ(b.config().multiplier, 1.0);
  EXPECT_EQ(b.config().jitter, 1.0);
  for (int i = 0; i < 20; ++i) EXPECT_LE(b.next().count(), 500);
}
