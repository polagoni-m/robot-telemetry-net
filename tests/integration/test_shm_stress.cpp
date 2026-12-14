// Multi-threaded stress tests for the shared-memory rings (run under TSan in
// CI). Every message carries its sequence number and a CRC-32 of its payload;
// receivers check both. RTN_STRESS_MSGS overrides the message count.
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "rtn/byte_order.hpp"
#include "rtn/crc32.hpp"
#include "rtn/shm.hpp"
#include "rtn/stats.hpp"

using namespace rtn;
using namespace rtn::shm;

namespace {

std::uint64_t stress_msgs(std::uint64_t dflt) {
  const char* e = std::getenv("RTN_STRESS_MSGS");  // NOLINT(concurrency-mt-unsafe)
  return e != nullptr ? std::strtoull(e, nullptr, 10) : dflt;
}

std::string topic(const char* what) {
  static std::atomic<int> n{0};
  return std::string("st_") + what + "_" + std::to_string(::getpid()) + "_" + std::to_string(n++);
}

// [0,8) seq | random bytes | [len-4, len) CRC-32 of [0, len-4)
void make_msg(std::vector<std::uint8_t>& m, std::uint64_t seq, std::size_t len, std::mt19937_64& rng) {
  m.resize(len);
  put_u64(m.data(), seq);
  for (std::size_t i = 8; i + 4 < len; i += 8) {
    const std::uint64_t r = rng();
    std::memcpy(m.data() + i, &r, std::min<std::size_t>(8, len - 4 - i));
  }
  put_u32(m.data() + len - 4, crc32(m.data(), len - 4));
}

bool msg_ok(const std::vector<std::uint8_t>& m, std::uint64_t seq) {
  return m.size() >= 12 && get_u64(m.data()) == seq &&
         get_u32(m.data() + m.size() - 4) == crc32(m.data(), m.size() - 4);
}

}  // namespace

class SpscStress : public ::testing::TestWithParam<WaitMode> {};

TEST_P(SpscStress, EveryMessageArrivesInOrderAndIntact) {
  const std::uint64_t n = stress_msgs(200'000);
  const std::string t = topic("spsc");
  TopicConfig cfg;
  cfg.kind = RingKind::Spsc;
  cfg.slot_count = 64;
  cfg.slot_payload = 256;  // messages up to 3000 B span up to 12 slots
  const WaitConfig w{GetParam(), 5'000};
  ShmPublisher pub(t, cfg, w);
  ShmSubscriber sub(t, w);
  std::atomic<std::uint64_t> bad{0}, received{0};
  std::thread consumer([&] {
    std::vector<std::uint8_t> m;
    MessageInfo info;
    for (std::uint64_t i = 0; i < n; ++i) {
      if (sub.receive(m, info, 10'000'000'000) != RecvStatus::Message) break;
      if (info.seq != i || !msg_ok(m, i)) bad.fetch_add(1);
      received.fetch_add(1);
    }
  });
  std::mt19937_64 rng(42);
  std::uniform_int_distribution<std::size_t> len(12, 3000);
  std::vector<std::uint8_t> m;
  for (std::uint64_t i = 0; i < n; ++i) {
    make_msg(m, i, len(rng), rng);
    ASSERT_EQ(pub.publish(m, 10'000'000'000), PublishResult::Ok) << i;
  }
  consumer.join();
  EXPECT_EQ(received.load(), n);
  EXPECT_EQ(bad.load(), 0U);
  EXPECT_EQ(sub.stats().lost, 0U);
}

INSTANTIATE_TEST_SUITE_P(WaitModes, SpscStress,
                         ::testing::Values(WaitMode::BusyPoll, WaitMode::Futex, WaitMode::Hybrid),
                         [](const ::testing::TestParamInfo<WaitMode>& i) {
                           return std::string(to_string(i.param));
                         });

TEST(BroadcastStress, SubscribersNeverSeeTornMessages) {
  const std::uint64_t n = stress_msgs(200'000);
  const std::string t = topic("bc");
  TopicConfig cfg;
  cfg.kind = RingKind::Broadcast;
  cfg.slot_count = 32;  // small ring: subscribers get overrun constantly
  cfg.slot_payload = 128;
  cfg.max_subscribers = 4;
  auto pub = std::make_unique<ShmPublisher>(t, cfg, WaitConfig{WaitMode::Hybrid, 2'000});
  constexpr int kSubs = 4;
  std::vector<std::unique_ptr<ShmSubscriber>> subs;
  for (int i = 0; i < kSubs; ++i) {
    subs.push_back(
        std::make_unique<ShmSubscriber>(t, WaitConfig{i % 2 ? WaitMode::BusyPoll : WaitMode::Hybrid, 2'000}));
  }
  std::atomic<std::uint64_t> bad{0};
  std::vector<std::uint64_t> got(kSubs, 0), lost(kSubs, 0), last(kSubs, 0);
  std::vector<std::thread> th;
  for (int i = 0; i < kSubs; ++i) {
    th.emplace_back([&, i] {
      ShmSubscriber& s = *subs[static_cast<std::size_t>(i)];
      std::vector<std::uint8_t> m;
      MessageInfo info;
      std::uint64_t prev = 0;
      bool first = true;
      for (;;) {
        if (s.receive(m, info, 200'000'000) != RecvStatus::Message) {
          if (s.publisher_state() == PublisherState::Closed && s.backlog() == 0) break;
          continue;
        }
        if (!msg_ok(m, info.seq) || (!first && info.seq <= prev)) bad.fetch_add(1);
        first = false;
        prev = info.seq;
        ++got[static_cast<std::size_t>(i)];
        if (info.seq == n - 1) break;
      }
      lost[static_cast<std::size_t>(i)] = s.stats().lost;
      last[static_cast<std::size_t>(i)] = prev;
    });
  }
  std::mt19937_64 rng(7);
  std::uniform_int_distribution<std::size_t> len(12, 1500);  // up to 12 slots per message
  std::vector<std::uint8_t> m;
  for (std::uint64_t i = 0; i < n; ++i) {
    make_msg(m, i, len(rng), rng);
    ASSERT_EQ(pub->publish(m), PublishResult::Ok);
  }
  pub.reset();  // Closed: lets subscribers that missed the last message finish
  for (auto& x : th) x.join();
  EXPECT_EQ(bad.load(), 0U);
  for (int i = 0; i < kSubs; ++i) {
    const auto k = static_cast<std::size_t>(i);
    EXPECT_GT(got[k], 0U);
    // Everything up to the last message seen is either received or counted lost.
    EXPECT_EQ(got[k] + lost[k], last[k] + 1) << "subscriber " << i;
  }
}

TEST(ShmPingPong, NoLostWakeupsWithFutex) {
  // Two Spsc topics, futex wait on both sides. A lost wake-up would surface as
  // a ~100 ms stall (the safety re-check interval); none may occur.
  const std::uint64_t n = std::min<std::uint64_t>(stress_msgs(200'000) / 10, 20'000);
  const std::string ab = topic("pp_ab"), ba = topic("pp_ba");
  TopicConfig cfg;
  cfg.slot_count = 8;
  cfg.slot_payload = 64;
  const WaitConfig w{WaitMode::Futex, 0};
  ShmPublisher pa(ab, cfg, w);
  ShmPublisher pb(ba, cfg, w);
  ShmSubscriber sb(ab, w);
  ShmSubscriber sa(ba, w);
  std::thread echo([&] {
    std::vector<std::uint8_t> m;
    MessageInfo info;
    for (std::uint64_t i = 0; i < n; ++i) {
      if (sb.receive(m, info, 5'000'000'000) != RecvStatus::Message) return;
      pb.publish(m);
    }
  });
  std::vector<std::uint8_t> m(16), r;
  MessageInfo info;
  std::uint64_t slow = 0, ok = 0;
  for (std::uint64_t i = 0; i < n; ++i) {
    put_u64(m.data(), i);
    const std::uint64_t t0 = mono_ns();
    pa.publish(m);
    if (sa.receive(r, info, 5'000'000'000) != RecvStatus::Message) break;
    if (mono_ns() - t0 > 90'000'000) ++slow;
    if (get_u64(r.data()) == i) ++ok;
  }
  echo.join();
  EXPECT_EQ(ok, n);
  EXPECT_EQ(slow, 0U);
  EXPECT_GT(sa.stats().sleeps + sb.stats().sleeps, 0U);
}
