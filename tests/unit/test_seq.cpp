#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <vector>

#include "rtn/seq.hpp"

using namespace rtn;
using V = SeqTracker::Verdict;

TEST(SeqArithmetic, WrapAware) {
  EXPECT_TRUE(seq_less(1, 2));
  EXPECT_FALSE(seq_less(2, 1));
  EXPECT_FALSE(seq_less(5, 5));
  EXPECT_TRUE(seq_less(0xFFFFFFFFU, 0));  // 0 comes right after 2^32-1
  EXPECT_TRUE(seq_less(0xFFFFFFF0U, 0x10));
  EXPECT_EQ(seq_diff(0, 0xFFFFFFFFU), 1);
  EXPECT_EQ(seq_diff(0xFFFFFFFFU, 0), -1);
  EXPECT_EQ(seq_diff(0x10, 0xFFFFFFF0U), 0x20);
  EXPECT_EQ(seq_diff(0x80000000U, 0), -(std::int64_t{1} << 31));
}

TEST(SeqTracker, InOrderStream) {
  SeqTracker t;
  EXPECT_EQ(t.on_packet(100), V::First);
  for (std::uint32_t s = 101; s < 200; ++s) EXPECT_EQ(t.on_packet(s), V::InOrder);
  const auto st = t.stats();
  EXPECT_EQ(st.unique, 100U);
  EXPECT_EQ(st.expected, 100U);
  EXPECT_EQ(st.lost, 0U);
  EXPECT_EQ(st.reordered, 0U);
  EXPECT_EQ(st.duplicates, 0U);
}

TEST(SeqTracker, LossReorderDuplicate) {
  SeqTracker t;
  // 0 1 3 2 2 5 9 ; missing: 4 6 7 8
  EXPECT_EQ(t.on_packet(0), V::First);
  EXPECT_EQ(t.on_packet(1), V::InOrder);
  EXPECT_EQ(t.on_packet(3), V::Gap);
  EXPECT_EQ(t.on_packet(2), V::Reordered);
  EXPECT_EQ(t.on_packet(2), V::Duplicate);
  EXPECT_EQ(t.on_packet(5), V::Gap);
  EXPECT_EQ(t.on_packet(9), V::Gap);
  EXPECT_EQ(t.on_packet(9), V::Duplicate);
  const auto st = t.stats();
  EXPECT_EQ(st.received, 8U);
  EXPECT_EQ(st.unique, 6U);
  EXPECT_EQ(st.duplicates, 2U);
  EXPECT_EQ(st.reordered, 1U);
  EXPECT_EQ(st.max_reorder_distance, 1U);
  EXPECT_EQ(st.expected, 10U);
  EXPECT_EQ(st.lost, 4U);
  EXPECT_NEAR(st.loss_ratio(), 0.4, 1e-12);
}

TEST(SeqTracker, WrapAroundIsNotLossOrReorder) {
  SeqTracker t;
  std::uint32_t s = 0xFFFFFFF0U;
  t.on_packet(s);
  for (int i = 0; i < 64; ++i) {
    ++s;  // wraps through 0
    EXPECT_EQ(t.on_packet(s), V::InOrder) << s;
  }
  const auto st = t.stats();
  EXPECT_EQ(st.expected, 65U);
  EXPECT_EQ(st.lost, 0U);
  EXPECT_EQ(st.reordered, 0U);
}

TEST(SeqTracker, ReorderAndDuplicateAcrossWrap) {
  SeqTracker t;
  t.on_packet(0xFFFFFFFEU);
  EXPECT_EQ(t.on_packet(1), V::Gap);        // skipped 0xFFFFFFFF and 0
  EXPECT_EQ(t.on_packet(0), V::Reordered);  // late, from before the wrap point
  EXPECT_EQ(t.on_packet(0xFFFFFFFFU), V::Reordered);
  EXPECT_EQ(t.on_packet(0xFFFFFFFEU), V::Duplicate);
  const auto st = t.stats();
  EXPECT_EQ(st.lost, 0U);
  EXPECT_EQ(st.expected, 4U);
  EXPECT_EQ(st.reordered, 2U);
  EXPECT_EQ(st.max_reorder_distance, 2U);
}

TEST(SeqTracker, ReorderedFirstPacketExtendsTheRange) {
  SeqTracker t;
  t.on_packet(10);
  EXPECT_EQ(t.on_packet(8), V::Reordered);
  const auto st = t.stats();
  EXPECT_EQ(st.expected, 3U);  // 8, 9, 10
  EXPECT_EQ(st.lost, 1U);
}

TEST(SeqTracker, VeryLatePacketsAreTooOld) {
  SeqTracker t(64);
  t.on_packet(0);
  t.on_packet(1000);
  EXPECT_EQ(t.on_packet(1), V::TooOld);
  EXPECT_EQ(t.stats().too_old, 1U);
}

TEST(SeqTracker, WindowSlidesCleanly) {
  // After the window slides, a position reused in the ring must not look "seen".
  SeqTracker t(64);
  for (std::uint32_t s = 0; s < 64; ++s) t.on_packet(s);
  t.on_packet(100);                          // skip 64..99
  EXPECT_EQ(t.on_packet(70), V::Reordered);  // ring slot of 6, must read as unseen
  EXPECT_EQ(t.on_packet(70), V::Duplicate);
}

TEST(SeqTracker, RandomShuffleMatchesGroundTruth) {
  std::mt19937 rng(99);
  for (int round = 0; round < 50; ++round) {
    const std::uint32_t start = static_cast<std::uint32_t>(rng());  // random, may wrap
    std::vector<std::uint32_t> sent;
    for (std::uint32_t i = 0; i < 2000; ++i) sent.push_back(start + i);
    // Drop ~5%, duplicate ~2%, then displace packets locally (bounded reorder).
    std::vector<std::uint32_t> wire;
    std::size_t dropped = 0;
    std::size_t duped = 0;
    for (std::size_t i = 0; i < sent.size(); ++i) {
      // Never drop the endpoints so "expected" is known exactly.
      if (i != 0 && i + 1 != sent.size() && rng() % 100 < 5) {
        ++dropped;
        continue;
      }
      wire.push_back(sent[i]);
      if (rng() % 100 < 2) {
        wire.push_back(sent[i]);
        ++duped;
      }
    }
    for (std::size_t i = 1; i + 1 < wire.size(); ++i) {
      if (rng() % 100 < 10)
        std::swap(wire[i], wire[i + 1 + rng() % std::min<std::size_t>(5, wire.size() - i - 1)]);
    }
    // Keep the first sequence number first so the tracker's origin is exact.
    auto it = std::find(wire.begin(), wire.end(), start);
    std::iter_swap(wire.begin(), it);
    SeqTracker t;
    for (std::uint32_t s : wire) t.on_packet(s);
    const auto st = t.stats();
    EXPECT_EQ(st.expected, sent.size());
    EXPECT_EQ(st.lost, dropped);
    EXPECT_EQ(st.duplicates, duped);
    EXPECT_EQ(st.unique, sent.size() - dropped);
  }
}
