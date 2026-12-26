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

namespace {
constexpr std::uint64_t kMs = 1'000'000;
}  // namespace

TEST(StreamTracker, RestartedSenderIsANewSession) {
  StreamTracker t;
  // First run: seq 0..999 every 10 ms; 5 of them are lost.
  std::uint64_t now = 50'000 * kMs;  // the two clocks do not have to agree
  std::uint64_t sent = 1'000 * kMs;
  for (std::uint32_t s = 0; s < 1000; ++s, now += 10 * kMs, sent += 10 * kMs) {
    if (s >= 500 && s < 505) continue;
    ASSERT_TRUE(StreamTracker::is_newest(t.on_packet(s, sent, now))) << s;
  }
  // Second run 300 ms later: accepted from its first packet, 2 are lost.
  now += 300 * kMs;
  sent += 300 * kMs;
  EXPECT_EQ(t.on_packet(0, sent, now), V::First);
  EXPECT_EQ(t.on_packet(3, sent + 30 * kMs, now + 30 * kMs), V::Gap);
  EXPECT_EQ(t.on_packet(4, sent + 40 * kMs, now + 40 * kMs), V::InOrder);
  const auto st = t.stats();
  EXPECT_EQ(st.restarts, 1U);
  EXPECT_EQ(st.expected, 1005U);  // 1000 + 5: the backward jump is not loss
  EXPECT_EQ(st.lost, 7U);
  EXPECT_EQ(st.unique, 998U);
  EXPECT_EQ(st.duplicates + st.reordered + st.too_old + st.other_session, 0U);
}

TEST(StreamTracker, PreviousSessionPacketsAreIgnoredAfterARestart) {
  StreamTracker t;
  // Old run: seq 0..99 sent at 1000..1990 ms, seq 98 not seen. New run from 2300 ms.
  for (std::uint32_t s = 0; s < 100; ++s) {
    if (s != 98) t.on_packet(s, (1000 + 10 * s) * kMs, (1000 + 10 * s) * kMs);
  }
  std::uint32_t n = 0;
  const auto next = [&] {
    const std::uint64_t ts = (2300 + 10 * n) * kMs;
    return t.on_packet(n++, ts, ts);
  };
  EXPECT_EQ(next(), V::First);
  const auto old = [&](std::uint32_t s) {
    return t.on_packet(s, (1000 + 10 * s) * kMs, (2300 + 10 * n) * kMs);
  };
  EXPECT_EQ(old(99), V::OtherSession);   // duplicate of the old run's last packet
  EXPECT_EQ(old(98), V::OtherSession);   // late, never seen
  EXPECT_EQ(old(100), V::OtherSession);  // late, sent after the last one we saw
  EXPECT_EQ(old(0), V::OtherSession);    // same seq as a packet of the new run
  for (int i = 0; i < 200; ++i) ASSERT_EQ(next(), V::InOrder);
  // The new run has passed the old run's sequence numbers: still told apart.
  EXPECT_EQ(old(98), V::OtherSession);
  EXPECT_EQ(old(100), V::OtherSession);
  EXPECT_EQ(next(), V::InOrder);
  const auto st = t.stats();
  EXPECT_EQ(st.restarts, 1U);
  EXPECT_EQ(st.other_session, 6U);
  EXPECT_EQ(st.lost, 1U);  // seq 98 of the old run
  EXPECT_EQ(st.expected, 100U + 202U);
}

TEST(StreamTracker, LateAndDuplicatePacketsAreNotARestart) {
  StreamTracker t;
  const auto send = [&](std::uint32_t s, std::uint64_t arrival_ms) {
    return t.on_packet(s, (1000 + 10 * s) * kMs, arrival_ms * kMs);
  };
  for (std::uint32_t s = 0; s < 50; ++s) {
    if (s < 20 || s >= 40) send(s, 1000 + 10 * s);
  }
  // A burst delayed by about a second arrives in order.
  for (std::uint32_t s = 20; s < 40; ++s) EXPECT_EQ(send(s, 2300 + s), V::Reordered);
  for (std::uint32_t s = 20; s < 40; ++s) EXPECT_EQ(send(s, 2350 + s), V::Duplicate);
  EXPECT_EQ(send(50, 2400), V::InOrder);
  const auto st = t.stats();
  EXPECT_EQ(st.restarts, 0U);
  EXPECT_EQ(st.other_session, 0U);
  EXPECT_EQ(st.lost, 0U);
}

TEST(StreamTracker, SequenceWrapIsNotARestart) {
  StreamTracker t;
  std::uint32_t s = 0xFFFFFFF0U;
  for (std::uint64_t i = 0; i < 64; ++i, ++s) {
    EXPECT_TRUE(StreamTracker::is_newest(t.on_packet(s, (1 + i) * kMs, (1 + i) * kMs)));
  }
  EXPECT_EQ(t.stats().restarts, 0U);
  EXPECT_EQ(t.stats().expected, 64U);
}

TEST(StreamTracker, RebootedSenderIsConfirmedByThreePackets) {
  StreamTracker t;
  // The sender's clock starts again near 0 after a reboot that takes 20 s.
  for (std::uint32_t s = 0; s < 100; ++s) t.on_packet(s, (900'000 + 10 * s) * kMs, (1000 + 10 * s) * kMs);
  const auto rebooted = [&](std::uint32_t s) {
    return t.on_packet(s, (4000 + 10 * s) * kMs, (22'000 + 10 * s) * kMs);
  };
  EXPECT_EQ(rebooted(0), V::OtherSession);
  EXPECT_EQ(rebooted(1), V::OtherSession);
  EXPECT_EQ(rebooted(2), V::First);
  EXPECT_EQ(rebooted(3), V::InOrder);
  // A packet from before the reboot carries the old clock: ignored.
  EXPECT_EQ(t.on_packet(100, 901'000 * kMs, 22'035 * kMs), V::OtherSession);
  EXPECT_EQ(rebooted(4), V::InOrder);
  const auto st = t.stats();
  EXPECT_EQ(st.restarts, 1U);
  EXPECT_EQ(st.lost, 0U);
}

TEST(StreamTracker, SingleVeryLatePacketDoesNotStartASession) {
  StreamTracker t;
  for (std::uint32_t s = 0; s < 1000; ++s) {
    const std::uint64_t ts = (1000 + 10 * s) * kMs;
    ASSERT_TRUE(StreamTracker::is_newest(t.on_packet(s, ts, ts)));
    // Every 100 packets one copy of an early packet turns up, 6 s or more late.
    if (s >= 700 && s % 100 == 0) {
      EXPECT_EQ(t.on_packet(s / 100, (1000 + s / 10) * kMs, ts), V::OtherSession);
    }
  }
  EXPECT_EQ(t.stats().restarts, 0U);
}

TEST(StreamTracker, ContinuesAfterTheReceiverClockStoodStill) {
  StreamTracker t;
  for (std::uint32_t s = 0; s < 10; ++s) t.on_packet(s, (1000 + 10 * s) * kMs, (1000 + 10 * s) * kMs);
  // Receiver suspended for a minute: its clock does not advance, the sender's does.
  const auto after = [&](std::uint32_t s) {
    return t.on_packet(s, (1000 + 10 * s) * kMs, (1100 + 10 * (s - 6000)) * kMs);
  };
  EXPECT_EQ(after(6000), V::OtherSession);
  EXPECT_EQ(after(6001), V::OtherSession);
  EXPECT_EQ(after(6002), V::Gap);
  EXPECT_EQ(after(6003), V::InOrder);
  EXPECT_EQ(t.stats().restarts, 0U);
}

TEST(StreamTracker, EqualSendTimesFallBackToTheSequenceNumber) {
  StreamTracker t;  // a sender that does not stamp its packets
  EXPECT_EQ(t.on_packet(5, 0, 1 * kMs), V::First);
  EXPECT_EQ(t.on_packet(6, 0, 2 * kMs), V::InOrder);
  EXPECT_EQ(t.on_packet(8, 0, 3 * kMs), V::Gap);
  EXPECT_EQ(t.on_packet(7, 0, 4 * kMs), V::Reordered);
  EXPECT_EQ(t.on_packet(7, 0, 5 * kMs), V::Duplicate);
  EXPECT_EQ(t.stats().restarts, 0U);
}

namespace {

/// A tracker that has followed a sender for 1 s, just before that sender's
/// machine reboots: rebooted(s) is packet s of the new boot (20 s later, with
/// the sender's clock near 0 again).
struct RebootCase {
  RebootCase() {
    for (std::uint32_t s = 0; s < 100; ++s) t.on_packet(s, (900'000 + 10 * s) * kMs, (1000 + 10 * s) * kMs);
  }
  V rebooted(std::uint32_t s) {
    now += 5 * kMs;
    return t.on_packet(s, (4000 + 10 * s) * kMs, now);
  }
  StreamTracker t;
  std::uint64_t now = 22'000 * kMs;
};

}  // namespace

TEST(StreamTracker, RebootIsFoundWhenEveryPacketArrivesTwice) {
  RebootCase c;
  std::uint32_t switched_at = UINT32_MAX;
  for (std::uint32_t s = 0; s < 50; ++s) {
    if (c.rebooted(s) == V::First) switched_at = s;
    c.rebooted(s);
  }
  EXPECT_EQ(switched_at, 2U);
  EXPECT_EQ(c.t.stats().restarts, 1U);
  EXPECT_EQ(c.t.stats().lost, 0U);
}

TEST(StreamTracker, RebootIsFoundWhenNeighboursArriveSwapped) {
  RebootCase c;
  std::uint32_t switched_at = UINT32_MAX;
  for (std::uint32_t s = 0; s < 50; s += 2) {
    if (c.rebooted(s + 1) == V::First) switched_at = s + 1;
    if (c.rebooted(s) == V::First) switched_at = s;
  }
  EXPECT_EQ(switched_at, 5U);  // 1, 3, 5 are the rising packets
  EXPECT_EQ(c.t.stats().restarts, 1U);
  EXPECT_EQ(c.t.stats().lost, 0U);
}

TEST(StreamTracker, RebootConfirmationStartsAgainForAnotherRestart) {
  // The rebooted sender's process restarts before three of its packets came
  // in: seq falls back while the send time goes on. The three packets must
  // come from one run.
  RebootCase c;
  EXPECT_EQ(c.rebooted(0), V::OtherSession);
  EXPECT_EQ(c.rebooted(1), V::OtherSession);
  const auto second_run = [&](std::uint32_t s) {
    c.now += 5 * kMs;
    return c.t.on_packet(s, (4500 + 10 * s) * kMs, c.now);
  };
  EXPECT_EQ(second_run(0), V::OtherSession);
  EXPECT_EQ(second_run(1), V::OtherSession);
  EXPECT_EQ(second_run(2), V::First);
  EXPECT_EQ(c.t.stats().restarts, 1U);
}

TEST(StreamTracker, RestartDuringConfirmationAfterAHighSeqIsFound) {
  // The first packet seen after the reboot already has a high seq; then the
  // sender's process restarts from 0. Its packets have lower numbers but later
  // send times, so they are not late neighbours of that first packet.
  RebootCase c;
  EXPECT_EQ(c.rebooted(100'000), V::OtherSession);
  std::uint32_t switched_at = UINT32_MAX;
  for (std::uint32_t s = 0; s < 50; ++s) {
    c.now += 10 * kMs;
    if (c.t.on_packet(s, (1'005'000 + 10 * s) * kMs, c.now) == V::First) switched_at = s;
  }
  EXPECT_EQ(switched_at, 2U);
  EXPECT_EQ(c.t.stats().restarts, 1U);
}

TEST(StreamTracker, OnePacketWithAFarOffTimeDoesNotHideAReboot) {
  // A forged or corrupt packet far ahead in seq and send time is held first.
  // The rebooted sender's packets are lower in both, but by much more than a
  // late neighbour could be.
  RebootCase c;
  EXPECT_EQ(c.t.on_packet(1'000'000, std::uint64_t{1} << 60, c.now), V::OtherSession);
  std::uint32_t switched_at = UINT32_MAX;
  for (std::uint32_t s = 0; s < 50; ++s) {
    if (c.rebooted(s) == V::First) switched_at = s;
  }
  EXPECT_EQ(switched_at, 2U);
  EXPECT_EQ(c.t.stats().restarts, 1U);
}

TEST(StreamTracker, RestartForgetsWhichPacketsWereSeen) {
  StreamTracker t;
  for (std::uint32_t s = 0; s < 100; ++s) t.on_packet(s, (1000 + 10 * s) * kMs, (1000 + 10 * s) * kMs);
  const auto second_run = [&](std::uint32_t s, std::uint64_t late_ms) {
    return t.on_packet(s, (3000 + 10 * s) * kMs, (3000 + 10 * s + late_ms) * kMs);
  };
  EXPECT_EQ(second_run(9, 0), V::First);
  // Seq 1..8 were seen in the first run, but not in this one.
  for (std::uint32_t s = 1; s < 9; ++s) EXPECT_EQ(second_run(s, 100), V::Reordered) << s;
  EXPECT_EQ(second_run(4, 120), V::Duplicate);
  EXPECT_EQ(t.stats().lost, 0U);
  EXPECT_EQ(t.stats().expected, 109U);
  EXPECT_EQ(t.stats().duplicates, 1U);
}

TEST(StreamTracker, OldPacketBelowTheFirstSeqOfTheNewSessionIsIgnored) {
  StreamTracker t;
  for (std::uint32_t s = 0; s < 100; ++s) t.on_packet(s, (1000 + 10 * s) * kMs, (1000 + 10 * s) * kMs);
  // The first 10 packets of the second run are lost.
  EXPECT_EQ(t.on_packet(10, 3100 * kMs, 3100 * kMs), V::First);
  // A duplicate of the first run's seq 5 fits before seq 10 by number; its
  // send time shows where it belongs.
  EXPECT_EQ(t.on_packet(5, 1050 * kMs, 3105 * kMs), V::OtherSession);
  EXPECT_EQ(t.stats().expected, 101U);
}
