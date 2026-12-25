// Shared memory between real processes (fork): cross-process delivery,
// publisher crash detection and takeover, and kill -9 of a publisher in the
// middle of a stream never exposing a half-written message.
#include <gtest/gtest.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "rtn/pattern.hpp"
#include "rtn/shm.hpp"
#include "rtn/stats.hpp"

using namespace rtn;
using namespace rtn::shm;

namespace {

std::string topic(const char* what) {
  static std::atomic<int> n{0};
  return std::string("pr_") + what + "_" + std::to_string(::getpid()) + "_" + std::to_string(n++);
}

/// Child process body: publish `count` pattern messages (0 = forever), then
/// optionally park until killed. Never returns.
[[noreturn]] void child_publisher(const std::string& t, const TopicConfig& cfg, std::uint64_t count,
                                  bool park, std::size_t max_len) {
  int rc = 0;
  try {
    ShmPublisher pub(t, cfg, WaitConfig{WaitMode::Hybrid, 5'000});
    pub.set_unlink_on_close(false);
    std::mt19937 rng(static_cast<unsigned>(::getpid()));
    std::uniform_int_distribution<std::size_t> len(12, max_len);
    std::vector<std::uint8_t> m;
    for (std::uint64_t i = 0; count == 0 || i < count; ++i) {
      m.resize(len(rng));
      fill_pattern(m.data(), m.size(), pub.next_seq());
      if (pub.publish(m, 5'000'000'000) != PublishResult::Ok) {
        rc = 3;
        break;
      }
    }
    while (park) {
      pub.heartbeat();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  } catch (...) {
    rc = 2;
  }
  ::_exit(rc);
}

bool wait_topic(const std::string& t) {
  for (int i = 0; i < 2000; ++i) {
    for (const auto& ti : list_topics()) {
      if (ti.topic == t && ti.valid) return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return false;
}

}  // namespace

TEST(ShmProcess, CrossProcessSpscDeliversEverything) {
  const std::string t = topic("x");
  TopicConfig cfg;
  cfg.kind = RingKind::Spsc;
  cfg.slot_count = 128;
  cfg.slot_payload = 512;
  constexpr std::uint64_t kN = 50'000;
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) child_publisher(t, cfg, kN, false, 4000);
  ShmSubscriber sub(t, WaitConfig{WaitMode::Futex, 0}, 5000);
  std::vector<std::uint8_t> m;
  MessageInfo info;
  std::uint64_t bad = 0, got = 0;
  for (; got < kN; ++got) {
    if (sub.receive(m, info, 5'000'000'000) != RecvStatus::Message) break;
    if (info.seq != got || !check_pattern(m.data(), m.size(), info.seq)) ++bad;
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  EXPECT_EQ(got, kN);
  EXPECT_EQ(bad, 0U);
  unlink_topic(t);
}

TEST(ShmProcess, DeadPublisherDetectedThenTakenOver) {
  const std::string t = topic("dead");
  TopicConfig cfg;
  cfg.kind = RingKind::Broadcast;
  cfg.slot_count = 64;
  cfg.slot_payload = 128;
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) child_publisher(t, cfg, 0, true, 100);  // publishes forever... until killed
  ASSERT_TRUE(wait_topic(t));
  ShmSubscriber sub(t, WaitConfig{WaitMode::Hybrid, 5'000}, 5000);
  std::vector<std::uint8_t> m;
  MessageInfo info;
  ASSERT_EQ(sub.receive(m, info, 5'000'000'000), RecvStatus::Message);
  EXPECT_EQ(sub.publisher_state(), PublisherState::Alive);
  const std::uint64_t gen = sub.generation();
  ::kill(pid, SIGKILL);
  int status = 0;
  ::waitpid(pid, &status, 0);
  EXPECT_EQ(sub.publisher_state(), PublisherState::Dead);
  // Drain what was committed before the kill: every message intact.
  std::uint64_t bad = 0;
  while (sub.receive(m, info, 0) == RecvStatus::Message) {
    if (!check_pattern(m.data(), m.size(), info.seq)) ++bad;
  }
  EXPECT_EQ(bad, 0U);
  const std::uint64_t next = info.seq + 1;
  // A new publisher takes the topic over: generation +1, sequence continues.
  ShmPublisher pub(t, cfg);
  EXPECT_EQ(pub.generation(), gen + 1);
  EXPECT_GE(pub.next_seq(), next);
  std::vector<std::uint8_t> out(40);
  fill_pattern(out.data(), out.size(), pub.next_seq());
  ASSERT_EQ(pub.publish(out), PublishResult::Ok);
  ASSERT_EQ(sub.receive(m, info, 1'000'000'000), RecvStatus::Message);
  EXPECT_EQ(m, out);
  EXPECT_EQ(info.generation, gen + 1);
  EXPECT_EQ(sub.stats().generation_changes, 1U);
  EXPECT_EQ(sub.publisher_state(), PublisherState::Alive);
}

TEST(ShmProcess, Kill9MidStreamNeverDeliversTornMessages) {
  // Kill the publisher at random moments while it streams fragmented
  // messages. The subscriber must see an exact prefix 0..k of the stream,
  // every message intact, then nothing.
  std::mt19937 rng(1234);
  std::uniform_int_distribution<int> delay_us(500, 20'000);
  for (int round = 0; round < 20; ++round) {
    const std::string t = topic("k9");
    TopicConfig cfg;
    cfg.kind = round % 2 ? RingKind::Spsc : RingKind::Broadcast;
    cfg.slot_count = 256;
    cfg.slot_payload = 64;  // messages up to 1000 B: up to 16 fragments
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) child_publisher(t, cfg, 0, false, 1000);
    ASSERT_TRUE(wait_topic(t));
    ShmSubscriber sub(t, WaitConfig{WaitMode::BusyPoll, 0}, 5000);
    std::vector<std::uint8_t> m;
    MessageInfo info;
    std::uint64_t bad = 0, got = 0, gaps = 0, expect = 0;
    bool first = true;
    const std::uint64_t kill_at = mono_ns() + static_cast<std::uint64_t>(delay_us(rng)) * 1000;
    bool killed = false;
    for (;;) {
      if (!killed && mono_ns() >= kill_at) {
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        killed = true;
      }
      const RecvStatus st = sub.receive(m, info, killed ? 0 : 1'000'000);
      if (st != RecvStatus::Message) {
        if (killed) break;
        continue;
      }
      if (!check_pattern(m.data(), m.size(), info.seq)) ++bad;
      if (!first && info.seq != expect) ++gaps;
      first = false;
      expect = info.seq + 1;
      ++got;
    }
    EXPECT_EQ(bad, 0U) << "round " << round;
    if (cfg.kind == RingKind::Spsc) {
      EXPECT_EQ(gaps, 0U) << "round " << round;  // reliable ring: no holes either
    }
    EXPECT_EQ(sub.publisher_state(), PublisherState::Dead);
    unlink_topic(t);
    (void)got;
  }
}

TEST(ShmProcess, StaleTopicOfDeadPublisherIsCleanedUp) {
  const std::string t = topic("stale");
  TopicConfig cfg;
  cfg.slot_count = 8;
  cfg.slot_payload = 64;
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) child_publisher(t, cfg, 1, true, 20);
  ASSERT_TRUE(wait_topic(t));
  ::kill(pid, SIGKILL);
  int status = 0;
  ::waitpid(pid, &status, 0);
  bool dead = false;
  for (const auto& ti : list_topics()) dead = dead || (ti.topic == t && ti.state == PublisherState::Dead);
  EXPECT_TRUE(dead);
  const auto removed = remove_stale_topics();
  EXPECT_NE(std::find(removed.begin(), removed.end(), t), removed.end());
  EXPECT_FALSE(unlink_topic(t));
}

TEST(ShmProcess, KilledSleeperDoesNotKeepThePublisherWaking) {
  // A subscriber killed inside futex_wait cannot withdraw its request to be
  // woken. The publisher may act on it once, not on every later message.
  const std::string t = topic("sleeper");
  TopicConfig cfg;
  cfg.kind = RingKind::Broadcast;
  cfg.slot_count = 64;
  cfg.slot_payload = 64;
  ShmPublisher pub(t, cfg);
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    try {
      ShmSubscriber sub(t, WaitConfig{WaitMode::Futex, 0});
      std::vector<std::uint8_t> m;
      MessageInfo info;
      for (;;) sub.receive(m, info, -1);
    } catch (...) {
      ::_exit(2);
    }
  }
  // Publish until the child had to be woken: from then on it sleeps between messages.
  const std::vector<std::uint8_t> msg(16, 1);
  for (int i = 0; i < 2000 && pub.stats().wakes == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_EQ(pub.publish(msg), PublishResult::Ok);
  }
  ASSERT_GE(pub.stats().wakes, 1U);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  ::kill(pid, SIGKILL);
  int status = 0;
  ::waitpid(pid, &status, 0);
  const std::uint64_t before = pub.stats().wakes;
  for (int i = 0; i < 1000; ++i) ASSERT_EQ(pub.publish(msg), PublishResult::Ok);
  EXPECT_LE(pub.stats().wakes - before, 1U);
}

TEST(ShmProcess, PublisherKilledDuringCreationLeavesNoTopic) {
  // The file size limit makes ftruncate() raise SIGXFSZ, so the child dies
  // while it creates the segment, before the header is valid.
  const std::string t = topic("halfway");
  TopicConfig cfg;
  cfg.slot_count = 8;
  cfg.slot_payload = 64;
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    const rlimit limit{0, 0};
    ::setrlimit(RLIMIT_CORE, &limit);
    ::setrlimit(RLIMIT_FSIZE, &limit);
    child_publisher(t, cfg, 1, false, 20);
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  ASSERT_TRUE(WIFSIGNALED(status));
  ASSERT_EQ(WTERMSIG(status), SIGXFSZ);
  bool listed = false;
  for (const auto& ti : list_topics()) listed = listed || ti.topic == t;
  EXPECT_FALSE(listed);
  // The next publisher can use the topic at once.
  try {
    ShmPublisher pub(t, cfg);
    ShmSubscriber sub(t);
    std::vector<std::uint8_t> m;
    MessageInfo info;
    ASSERT_EQ(pub.publish(std::vector<std::uint8_t>(16, 1)), PublishResult::Ok);
    EXPECT_EQ(sub.receive(m, info, 1'000'000'000), RecvStatus::Message);
  } catch (const std::exception& e) {
    ADD_FAILURE() << e.what();
    unlink_topic(t);
  }
}

TEST(ShmProcess, ClosingPublisherNeverUnlinksItsSuccessor) {
  // One publisher closes while the next one waits for the topic. Whichever
  // way the two interleave, the new publisher's topic must have its name.
  const std::string t = topic("handover");
  TopicConfig cfg;
  cfg.slot_count = 8;
  cfg.slot_payload = 64;
  int nameless = 0;
  constexpr int kRounds = 500;
  for (int r = 0; r < kRounds; ++r) {
    auto old_pub = std::make_unique<ShmPublisher>(t, cfg);
    std::unique_ptr<ShmPublisher> next;
    std::atomic<bool> trying{false};
    std::thread successor([&] {
      const std::uint64_t deadline = mono_ns() + 5'000'000'000ULL;
      while (!next && mono_ns() < deadline) {
        try {
          next = std::make_unique<ShmPublisher>(t, cfg);
        } catch (const std::runtime_error&) {  // still has a live publisher
        }
        trying = true;
      }
    });
    while (!trying) std::this_thread::yield();
    old_pub.reset();
    successor.join();
    ASSERT_TRUE(next) << "round " << r;
    try {
      ShmSubscriber sub(t);
      EXPECT_EQ(sub.publisher_state(), PublisherState::Alive);
    } catch (const std::runtime_error&) {
      ++nameless;
    }
  }
  EXPECT_EQ(nameless, 0) << "of " << kRounds;
  EXPECT_FALSE(unlink_topic(t));  // the last publisher removed the name itself
}
