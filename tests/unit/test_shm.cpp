// Shared-memory transport: single-threaded behaviour of both ring kinds,
// fragmentation, limits, liveness, takeover and name cleanup.
#include <gtest/gtest.h>
#include <unistd.h>
#include <algorithm>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "rtn/pattern.hpp"
#include "rtn/shm.hpp"
#include "rtn/stats.hpp"

using namespace rtn;
using namespace rtn::shm;

namespace {

std::string unique_topic(const char* what) {
  static std::atomic<int> n{0};
  return std::string("ut_") + what + "_" + std::to_string(::getpid()) + "_" + std::to_string(n++);
}

std::vector<std::uint8_t> pattern(std::size_t len, std::uint64_t seq) {
  std::vector<std::uint8_t> v(len);
  fill_pattern(v.data(), len, seq);
  return v;
}

TopicConfig spsc(std::uint32_t slots, std::uint32_t payload) {
  TopicConfig c;
  c.kind = RingKind::Spsc;
  c.slot_count = slots;
  c.slot_payload = payload;
  return c;
}

TopicConfig bcast(std::uint32_t slots, std::uint32_t payload, std::uint32_t subs = 4) {
  TopicConfig c;
  c.kind = RingKind::Broadcast;
  c.slot_count = slots;
  c.slot_payload = payload;
  c.max_subscribers = subs;
  return c;
}

}  // namespace

TEST(ShmNames, PrefixAndValidation) {
  EXPECT_EQ(shm_name("imu"), "/rtnshm_imu");
  EXPECT_THROW(shm_name(""), std::invalid_argument);
  EXPECT_THROW(shm_name("a/b"), std::invalid_argument);
  EXPECT_THROW(shm_name(".."), std::invalid_argument);
  EXPECT_THROW(shm_name(std::string(201, 'x')), std::invalid_argument);
}

TEST(ShmConfig, RejectsBadGeometry) {
  EXPECT_THROW(ShmPublisher(unique_topic("geo"), spsc(3, 64)), std::invalid_argument);
  EXPECT_THROW(ShmPublisher(unique_topic("geo"), spsc(1, 64)), std::invalid_argument);
  EXPECT_THROW(ShmPublisher(unique_topic("geo"), spsc(8, 0)), std::invalid_argument);
}

TEST(ShmSpsc, RoundTripManySizesIncludingFragments) {
  const std::string t = unique_topic("rt");
  ShmPublisher pub(t, spsc(64, 64));
  ShmSubscriber sub(t);
  std::vector<std::uint8_t> out;
  MessageInfo info;
  std::uint64_t seq = 0;
  for (std::size_t len : std::vector<std::size_t>{0, 1, 7, 8, 12, 63, 64, 65, 200, 1000, 64 * 32}) {
    const auto m = pattern(len, seq);
    ASSERT_EQ(pub.publish(m), PublishResult::Ok) << len;
    ASSERT_EQ(sub.receive(out, info, 0), RecvStatus::Message) << len;
    EXPECT_EQ(info.seq, seq);
    EXPECT_EQ(out, m) << len;
    EXPECT_EQ(info.lost_before, 0U);
    EXPECT_GT(info.t_pub_ns, 0U);
    ++seq;
  }
  EXPECT_EQ(sub.receive(out, info, 0), RecvStatus::Timeout);
  EXPECT_EQ(sub.stats().received, seq);
}

TEST(ShmSpsc, FullRingReportsFullThenRecovers) {
  const std::string t = unique_topic("full");
  ShmPublisher pub(t, spsc(4, 64));
  ShmSubscriber sub(t);
  const auto m = pattern(64, 0);
  for (int i = 0; i < 4; ++i) ASSERT_EQ(pub.publish(m, 0), PublishResult::Ok);
  EXPECT_EQ(pub.publish(m, 0), PublishResult::Full);
  EXPECT_EQ(pub.backlog(), 4U);
  // A bounded wait gives up too.
  const std::uint64_t t0 = mono_ns();
  EXPECT_EQ(pub.publish(m, 5'000'000), PublishResult::Full);
  EXPECT_GE(mono_ns() - t0, 5'000'000U);
  std::vector<std::uint8_t> out;
  MessageInfo info;
  ASSERT_EQ(sub.receive(out, info, 0), RecvStatus::Message);
  EXPECT_EQ(pub.publish(m, 0), PublishResult::Ok);
  EXPECT_EQ(pub.stats().full_fails, 2U);
}

TEST(ShmSpsc, MessageLargerThanRingIsRejected) {
  const std::string t = unique_topic("big");
  ShmPublisher pub(t, spsc(8, 64));
  EXPECT_EQ(pub.max_message(), 8U * 64U);
  std::vector<std::uint8_t> m(8 * 64 + 1);
  EXPECT_EQ(pub.publish(m), PublishResult::TooLarge);
  m.resize(8 * 64);
  ShmSubscriber sub(t);
  EXPECT_EQ(pub.publish(m), PublishResult::Ok);
}

TEST(ShmSpsc, OnlyOneSubscriber) {
  const std::string t = unique_topic("one");
  ShmPublisher pub(t, spsc(8, 64));
  ShmSubscriber a(t);
  EXPECT_THROW(ShmSubscriber b(t), std::runtime_error);
}

TEST(ShmSpsc, RestartedSubscriberResumesWithoutLoss) {
  const std::string t = unique_topic("resume");
  ShmPublisher pub(t, spsc(16, 64));
  std::vector<std::uint8_t> out;
  MessageInfo info;
  {
    ShmSubscriber sub(t);
    for (int i = 0; i < 5; ++i) ASSERT_EQ(pub.publish(pattern(40, pub.next_seq())), PublishResult::Ok);
    for (int i = 0; i < 2; ++i) ASSERT_EQ(sub.receive(out, info, 0), RecvStatus::Message);
  }
  ShmSubscriber again(t);
  for (std::uint64_t s = 2; s < 5; ++s) {
    ASSERT_EQ(again.receive(out, info, 0), RecvStatus::Message);
    EXPECT_EQ(info.seq, s);
    EXPECT_TRUE(check_pattern(out.data(), out.size(), s));
  }
}

TEST(ShmBroadcast, SlowSubscriberIsOverrunAndCountsLoss) {
  const std::string t = unique_topic("lap");
  ShmPublisher pub(t, bcast(8, 64));
  ShmSubscriber sub(t);
  for (std::uint64_t s = 0; s < 100; ++s) ASSERT_EQ(pub.publish(pattern(48, s)), PublishResult::Ok);
  std::vector<std::uint8_t> out;
  MessageInfo info;
  std::uint64_t got = 0, last = 0;
  bool first = true;
  while (sub.receive(out, info, 0) == RecvStatus::Message) {
    EXPECT_TRUE(check_pattern(out.data(), out.size(), info.seq));
    if (!first) {
      EXPECT_GT(info.seq, last);
    }
    first = false;
    last = info.seq;
    ++got;
  }
  EXPECT_EQ(last, 99U);
  EXPECT_LE(got, 8U);
  EXPECT_EQ(got + sub.stats().lost, 100U);
  EXPECT_GE(sub.stats().overruns, 1U);
}

TEST(ShmBroadcast, IndependentSubscribersAndFragments) {
  const std::string t = unique_topic("multi");
  ShmPublisher pub(t, bcast(64, 64, 3));
  ShmSubscriber a(t), b(t), c(t);
  EXPECT_THROW(ShmSubscriber d(t), std::runtime_error);  // max_subscribers = 3
  for (std::uint64_t s = 0; s < 6; ++s)
    ASSERT_EQ(pub.publish(pattern(150, s)), PublishResult::Ok);  // 3 slots each
  std::vector<std::uint8_t> out;
  MessageInfo info;
  for (ShmSubscriber* sub : {&a, &b, &c}) {
    for (std::uint64_t s = 0; s < 6; ++s) {
      ASSERT_EQ(sub->receive(out, info, 0), RecvStatus::Message);
      EXPECT_EQ(info.seq, s);
      EXPECT_TRUE(check_pattern(out.data(), out.size(), s));
    }
    EXPECT_EQ(sub->stats().lost, 0U);
  }
  EXPECT_EQ(pub.max_message(), 32U * 64U);
}

TEST(ShmBroadcast, LateSubscriberStartsAtNextMessage) {
  const std::string t = unique_topic("late");
  ShmPublisher pub(t, bcast(16, 64));
  ASSERT_EQ(pub.publish(pattern(20, 0)), PublishResult::Ok);
  ShmSubscriber sub(t);
  std::vector<std::uint8_t> out;
  MessageInfo info;
  EXPECT_EQ(sub.receive(out, info, 0), RecvStatus::Timeout);
  ASSERT_EQ(pub.publish(pattern(20, 1)), PublishResult::Ok);
  ASSERT_EQ(sub.receive(out, info, 0), RecvStatus::Message);
  EXPECT_EQ(info.seq, 1U);
}

TEST(ShmWait, TimeoutIsRespectedInEveryMode) {
  for (WaitMode m : {WaitMode::Futex, WaitMode::BusyPoll, WaitMode::Hybrid}) {
    const std::string t = unique_topic("to");
    ShmPublisher pub(t, spsc(8, 64));
    ShmSubscriber sub(t, WaitConfig{m, 1'000'000});
    std::vector<std::uint8_t> out;
    MessageInfo info;
    const std::uint64_t t0 = mono_ns();
    EXPECT_EQ(sub.receive(out, info, 20'000'000), RecvStatus::Timeout) << to_string(m);
    const std::uint64_t dt = mono_ns() - t0;
    EXPECT_GE(dt, 20'000'000U) << to_string(m);
    EXPECT_LT(dt, 1'000'000'000U) << to_string(m);
  }
}

TEST(ShmWait, FutexSleeperIsWokenByPublish) {
  const std::string t = unique_topic("wake");
  ShmPublisher pub(t, spsc(8, 64));
  ShmSubscriber sub(t, WaitConfig{WaitMode::Futex, 0});
  std::thread th([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    pub.publish(pattern(32, 0));
  });
  std::vector<std::uint8_t> out;
  MessageInfo info;
  const std::uint64_t t0 = mono_ns();
  EXPECT_EQ(sub.receive(out, info, 5'000'000'000), RecvStatus::Message);
  th.join();
  EXPECT_LT(mono_ns() - t0, 1'000'000'000U);
  EXPECT_GE(sub.stats().sleeps, 1U);
  EXPECT_GE(pub.stats().wakes, 1U);
}

TEST(ShmLiveness, AliveStaleClosed) {
  const std::string t = unique_topic("live");
  auto pub = std::make_unique<ShmPublisher>(t, spsc(8, 64));
  pub->set_unlink_on_close(false);
  ShmSubscriber sub(t);
  EXPECT_EQ(sub.publisher_state(), PublisherState::Alive);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  EXPECT_EQ(sub.publisher_state(10'000'000), PublisherState::Stale);
  pub->heartbeat();
  EXPECT_EQ(sub.publisher_state(10'000'000), PublisherState::Alive);
  pub.reset();
  EXPECT_EQ(sub.publisher_state(), PublisherState::Closed);
  EXPECT_TRUE(unlink_topic(t));
  EXPECT_FALSE(unlink_topic(t));
}

TEST(ShmTakeover, SecondLivePublisherRefusedClosedOneTakenOver) {
  const std::string t = unique_topic("take");
  auto pub = std::make_unique<ShmPublisher>(t, spsc(8, 64));
  EXPECT_THROW(ShmPublisher dup(t, spsc(8, 64)), std::runtime_error);
  pub->set_unlink_on_close(false);
  ShmSubscriber sub(t);
  ASSERT_EQ(pub->publish(pattern(16, 0)), PublishResult::Ok);
  const std::uint64_t gen1 = pub->generation();
  pub.reset();
  EXPECT_THROW(ShmPublisher wrong(t, spsc(16, 64)), std::runtime_error);  // geometry differs
  ShmPublisher next(t, spsc(8, 64));
  EXPECT_EQ(next.generation(), gen1 + 1);
  EXPECT_EQ(next.next_seq(), 1U);  // sequence continues
  ASSERT_EQ(next.publish(pattern(16, 1)), PublishResult::Ok);
  std::vector<std::uint8_t> out;
  MessageInfo info;
  ASSERT_EQ(sub.receive(out, info, 0), RecvStatus::Message);
  EXPECT_EQ(info.seq, 0U);
  ASSERT_EQ(sub.receive(out, info, 0), RecvStatus::Message);
  EXPECT_EQ(info.seq, 1U);
  EXPECT_EQ(info.generation, gen1 + 1);
  EXPECT_EQ(sub.stats().generation_changes, 1U);
}

TEST(ShmCleanup, ListAndRemoveStale) {
  const std::string live = unique_topic("ls_live");
  const std::string closed = unique_topic("ls_closed");
  ShmPublisher a(live, bcast(8, 64));
  {
    ShmPublisher b(closed, spsc(8, 64));
    b.set_unlink_on_close(false);
  }
  bool saw_live = false, saw_closed = false;
  for (const auto& ti : list_topics()) {
    if (ti.topic == live) {
      saw_live = true;
      EXPECT_TRUE(ti.valid);
      EXPECT_EQ(ti.state, PublisherState::Alive);
      EXPECT_EQ(ti.kind, RingKind::Broadcast);
      EXPECT_EQ(ti.publisher_pid, ::getpid());
    }
    if (ti.topic == closed) {
      saw_closed = true;
      EXPECT_EQ(ti.state, PublisherState::Closed);
    }
  }
  EXPECT_TRUE(saw_live);
  EXPECT_TRUE(saw_closed);
  const auto removed = remove_stale_topics();
  EXPECT_NE(std::find(removed.begin(), removed.end(), closed), removed.end());
  EXPECT_EQ(std::find(removed.begin(), removed.end(), live), removed.end());
}

TEST(ShmCleanup, PublisherUnlinksOnClose) {
  const std::string t = unique_topic("unl");
  { ShmPublisher p(t, spsc(8, 64)); }
  EXPECT_FALSE(unlink_topic(t));
  EXPECT_THROW(ShmSubscriber s(t), std::runtime_error);  // no publisher, no topic
}
