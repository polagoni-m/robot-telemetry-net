// rtn_shm: inspect and exercise shared-memory topics.
//
//   rtn_shm ls                          list /dev/shm/rtnshm_* with publisher state
//   rtn_shm clean                       unlink topics whose publisher is dead or closed
//   rtn_shm rm TOPIC                    unlink one topic
//   rtn_shm pub --topic T [--kind spsc|broadcast] [--slots N] [--slot-size B]
//               [--size B] [--rate HZ] [--count N] [--duration S] [--keep]
//                                       publish pattern payloads (verifiable by sub / logs)
//   rtn_shm sub --topic T [--wait futex|busypoll|hybrid] [--duration S] [--count N]
//                                       receive, verify the pattern, print a JSON summary
#include <signal.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "args.hpp"
#include "rtn/pattern.hpp"
#include "rtn/shm.hpp"
#include "rtn/stats.hpp"

using namespace rtn;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) {
  g_stop = true;
}

void usage() {
  std::puts(
      "rtn_shm ls | clean | rm TOPIC\n"
      "rtn_shm pub --topic T [--kind spsc|broadcast] [--slots 256] [--slot-size 1024] [--size 256]\n"
      "            [--rate HZ (0 = as fast as possible)] [--count N] [--duration S] [--keep]\n"
      "            [--subs-timeout-ms MS: wait for a subscriber before publishing (spsc)]\n"
      "rtn_shm sub --topic T [--wait futex|busypoll|hybrid] [--duration S] [--count N] [--quiet]");
}

shm::WaitMode parse_wait(const std::string& s) {
  if (s == "futex") return shm::WaitMode::Futex;
  if (s == "busypoll") return shm::WaitMode::BusyPoll;
  if (s == "hybrid") return shm::WaitMode::Hybrid;
  throw std::runtime_error("--wait must be futex, busypoll or hybrid");
}

int cmd_ls() {
  const auto topics = shm::list_topics();
  std::printf("%-28s %-9s %6s %9s %5s %8s %-7s %4s %12s %4s\n", "topic", "kind", "slots", "slot_B", "subs",
              "pid", "state", "gen", "published", "MiB");
  for (const auto& t : topics) {
    if (!t.valid) {
      std::printf("%-28s (not an rtn segment or wrong layout version)\n", t.topic.c_str());
      continue;
    }
    std::printf("%-28s %-9s %6u %9u %5u %8d %-7s %4llu %12llu %4.1f\n", t.topic.c_str(),
                shm::to_string(t.kind), t.slot_count, t.slot_payload, t.subscribers,
                static_cast<int>(t.publisher_pid), shm::to_string(t.state),
                static_cast<unsigned long long>(t.generation), static_cast<unsigned long long>(t.published),
                static_cast<double>(t.size_bytes) / 1048576.0);
  }
  return 0;
}

int cmd_pub(const tools::Args& a) {
  const std::string topic = a.str("topic", "");
  if (topic.empty()) throw std::runtime_error("--topic is required");
  shm::TopicConfig cfg;
  const std::string kind = a.str("kind", "spsc");
  cfg.kind = kind == "broadcast" ? shm::RingKind::Broadcast : shm::RingKind::Spsc;
  cfg.slot_count = static_cast<std::uint32_t>(a.num("slots", 256));
  cfg.slot_payload = static_cast<std::uint32_t>(a.num("slot-size", 1024));
  cfg.max_subscribers = static_cast<std::uint32_t>(a.num("max-subs", 8));
  const auto size = static_cast<std::size_t>(a.num("size", 256));
  const double rate = a.real("rate", 1000);
  const auto count = static_cast<std::uint64_t>(a.num("count", 0));
  const double duration = a.real("duration", 0);
  const bool keep = a.flag("keep");
  const int subs_timeout_ms = static_cast<int>(a.num("subs-timeout-ms", 0));
  a.check_unknown();

  shm::ShmPublisher pub(topic, cfg, shm::WaitConfig{shm::WaitMode::Hybrid, 20'000});
  pub.set_unlink_on_close(!keep);
  if (subs_timeout_ms > 0) {
    const std::uint64_t until =
        mono_ns() + static_cast<std::uint64_t>(subs_timeout_ms) * std::uint64_t{1'000'000};
    while (!g_stop && mono_ns() < until) {
      bool has = false;
      for (const auto& t : shm::list_topics()) has = has || (t.topic == topic && t.subscribers > 0);
      if (has) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  std::vector<std::uint8_t> buf(size);
  const std::uint64_t t0 = mono_ns();
  const std::uint64_t end = duration > 0 ? t0 + static_cast<std::uint64_t>(duration * 1e9) : UINT64_MAX;
  const double period = rate > 0 ? 1e9 / rate : 0;
  std::uint64_t sent = 0, full = 0;
  while (!g_stop && (count == 0 || sent < count)) {
    const std::uint64_t now = mono_ns();
    if (now >= end) break;
    if (period > 0) {
      const auto due = t0 + static_cast<std::uint64_t>(static_cast<double>(sent) * period);
      if (now < due) {
        if (due - now > 200'000) {
          std::this_thread::sleep_for(std::chrono::nanoseconds(due - now - 100'000));
        }
        continue;
      }
    }
    fill_pattern(buf.data(), buf.size(), pub.next_seq());
    if (pub.publish(buf, 100'000'000) == shm::PublishResult::Ok) {
      ++sent;
    } else {
      ++full;
      if (count == 0 && duration == 0) continue;
    }
  }
  const double secs = static_cast<double>(mono_ns() - t0) / 1e9;
  std::printf(
      "{\"topic\":\"%s\",\"kind\":\"%s\",\"published\":%llu,\"full\":%llu,\"seconds\":%.3f,\"msgs_per_s\":%."
      "1f,"
      "\"generation\":%llu,\"backlog\":%llu}\n",
      topic.c_str(), shm::to_string(pub.kind()), static_cast<unsigned long long>(sent),
      static_cast<unsigned long long>(full), secs, static_cast<double>(sent) / secs,
      static_cast<unsigned long long>(pub.generation()), static_cast<unsigned long long>(pub.backlog()));
  return 0;
}

int cmd_sub(const tools::Args& a) {
  const std::string topic = a.str("topic", "");
  if (topic.empty()) throw std::runtime_error("--topic is required");
  const shm::WaitConfig w{parse_wait(a.str("wait", "hybrid")), 20'000};
  const double duration = a.real("duration", 0);
  const auto count = static_cast<std::uint64_t>(a.num("count", 0));
  const bool quiet = a.flag("quiet");
  a.check_unknown();
  shm::ShmSubscriber sub(topic, w, 5000);
  std::vector<std::uint8_t> buf;
  shm::MessageInfo info;
  std::uint64_t got = 0, bad = 0;
  const std::uint64_t t0 = mono_ns();
  const std::uint64_t end = duration > 0 ? t0 + static_cast<std::uint64_t>(duration * 1e9) : UINT64_MAX;
  while (!g_stop && (count == 0 || got < count) && mono_ns() < end) {
    if (sub.receive(buf, info, 100'000'000) != shm::RecvStatus::Message) {
      const auto st = sub.publisher_state();
      if (st == shm::PublisherState::Dead || st == shm::PublisherState::Closed) {
        if (!quiet) std::fprintf(stderr, "publisher %s\n", shm::to_string(st));
        if (st == shm::PublisherState::Closed) break;
      }
      continue;
    }
    ++got;
    if (!check_pattern(buf.data(), buf.size(), info.seq)) ++bad;
  }
  const auto& s = sub.stats();
  std::printf(
      "{\"topic\":\"%s\",\"received\":%llu,\"pattern_errors\":%llu,\"lost\":%llu,\"overruns\":%llu,"
      "\"sleeps\":%llu,\"generation_changes\":%llu,\"publisher\":\"%s\"}\n",
      topic.c_str(), static_cast<unsigned long long>(got), static_cast<unsigned long long>(bad),
      static_cast<unsigned long long>(s.lost), static_cast<unsigned long long>(s.overruns),
      static_cast<unsigned long long>(s.sleeps), static_cast<unsigned long long>(s.generation_changes),
      shm::to_string(sub.publisher_state()));
  return bad == 0 ? 0 : 2;
}

}  // namespace

int main(int argc, char** argv) {
  ::signal(SIGINT, on_signal);
  ::signal(SIGTERM, on_signal);
  if (argc < 2) {
    usage();
    return 1;
  }
  const std::string cmd = argv[1];
  try {
    if (cmd == "ls") return cmd_ls();
    if (cmd == "clean") {
      for (const auto& t : shm::remove_stale_topics()) std::printf("removed %s\n", t.c_str());
      return 0;
    }
    if (cmd == "rm") {
      if (argc < 3) throw std::runtime_error("rm needs a topic");
      return shm::unlink_topic(argv[2]) ? 0 : 1;
    }
    const tools::Args a(argc - 1, argv + 1, {"keep", "quiet"});
    if (a.help() || cmd == "-h" || cmd == "--help") {
      usage();
      return 0;
    }
    if (cmd == "pub") return cmd_pub(a);
    if (cmd == "sub") return cmd_sub(a);
    usage();
    return 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "rtn_shm: %s\n", e.what());
    return 1;
  }
}
