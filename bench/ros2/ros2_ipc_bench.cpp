// ros2_ipc_bench: the same two-process latency / throughput measurement as
// rtn_ipc_bench, over ROS 2 (rclcpp) publish/subscribe between two processes
// on one host, with default settings: the default RMW (Fast DDS in Jazzy),
// QoS depth 10 (reliable, volatile), std_msgs/UInt8MultiArray, single-threaded
// executor. No loaned messages and no Fast DDS data-sharing configuration
// (UInt8MultiArray is unbounded, which rules out both without a custom
// fixed-size message type).
//
// Same options and CSV columns as rtn_ipc_bench (transport column "ros2").
#include <sched.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <rclcpp/rclcpp.hpp>
#include <std_msgs/msg/u_int8_multi_array.hpp>
#include <string>

#include "rtn/byte_order.hpp"
#include "rtn/stats.hpp"

using rtn::get_u64;
using rtn::mono_ns;
using rtn::put_u64;
using Msg = std_msgs::msg::UInt8MultiArray;

namespace {

constexpr std::uint64_t kStop = UINT64_MAX;

struct Opts {
  std::string mode = "latency";
  std::size_t size = 64;
  double duration = 3, warmup = 1;
  std::size_t max_samples = 2'000'000;
  int cpu_a = -1, cpu_b = -1, rt_prio = 0;
  std::string label, csv;
};

struct BResult {
  std::uint64_t msgs = 0, bytes = 0, lost = 0, first_ns = 0, last_ns = 0, errors = 0;
  std::int32_t rt_ok = 0;
  std::int32_t pad = 0;
};

int apply_sched(int cpu, int prio) {
  if (cpu >= 0) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<std::size_t>(cpu), &set);
    if (::sched_setaffinity(0, sizeof set, &set) != 0) std::perror("sched_setaffinity");
  }
  if (prio <= 0) return 0;
  sched_param sp{};
  sp.sched_priority = prio;
  if (::sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
    std::perror("sched_setscheduler(SCHED_FIFO)");
    return 0;
  }
  if (::mlockall(MCL_CURRENT | MCL_FUTURE) != 0) std::perror("mlockall (continuing)");
  return ::sched_getscheduler(0) == SCHED_FIFO ? 1 : 0;
}

/// Wait until pub has a subscriber and sub has a publisher (discovery done).
void wait_matched(rclcpp::Executor& ex, const rclcpp::PublisherBase& pub,
                  const rclcpp::SubscriptionBase& sub) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (rclcpp::ok() && std::chrono::steady_clock::now() < until &&
         (pub.get_subscription_count() == 0 || sub.get_publisher_count() == 0)) {
    ex.spin_some(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

BResult run_b(const Opts& o, const std::string& ping, const std::string& pong) {
  BResult r;
  auto node = std::make_shared<rclcpp::Node>("rtn_bench_b");
  auto pub = node->create_publisher<Msg>(pong, rclcpp::QoS(10));
  bool done = false, counting = false;
  std::uint64_t expect = 0;
  auto sub = node->create_subscription<Msg>(ping, rclcpp::QoS(10), [&](const Msg& m) {
    if (m.data.size() < 24) return;
    const std::uint64_t seq = get_u64(m.data.data());
    if (seq == kStop) {
      done = true;
      return;
    }
    if (o.mode == "latency") {
      pub->publish(m);
      return;
    }
    const std::uint64_t now = mono_ns();
    if (get_u64(m.data.data() + 8) < get_u64(m.data.data() + 16)) return;  // warm-up
    if (!counting) {
      counting = true;
      r.first_ns = now;
      expect = seq;
    }
    if (seq > expect) r.lost += seq - expect;
    if (seq >= expect) expect = seq + 1;
    ++r.msgs;
    r.bytes += m.data.size();
    r.last_ns = now;
  });
  rclcpp::executors::SingleThreadedExecutor ex;
  ex.add_node(node);
  wait_matched(ex, *pub, *sub);
  const auto give_up =
      std::chrono::steady_clock::now() + std::chrono::seconds(static_cast<long>(o.warmup + o.duration) + 60);
  while (rclcpp::ok() && !done && std::chrono::steady_clock::now() < give_up) {
    ex.spin_once(std::chrono::milliseconds(100));
  }
  return r;
}

struct AResult {
  rtn::LatencyRecorder rtt;
  std::uint64_t timeouts = 0;
  double measured_s = 0;
};

AResult run_a(const Opts& o, const std::string& ping, const std::string& pong) {
  AResult r;
  auto node = std::make_shared<rclcpp::Node>("rtn_bench_a");
  auto pub = node->create_publisher<Msg>(ping, rclcpp::QoS(10));
  Msg m;
  m.data.assign(o.size, 0x5A);
  std::uint64_t seq = 0, t_send = 0, warm_end = 0, end = 0, measure_start = 0, last_rx = 0;
  bool waiting = false;
  auto send = [&] {
    t_send = mono_ns();
    put_u64(m.data.data(), seq);
    put_u64(m.data.data() + 8, t_send);
    put_u64(m.data.data() + 16, warm_end);
    pub->publish(m);
    waiting = true;
  };
  auto sub = node->create_subscription<Msg>(pong, rclcpp::QoS(10), [&](const Msg& reply) {
    if (reply.data.size() < 24 || get_u64(reply.data.data()) != seq) return;
    const std::uint64_t now = mono_ns();
    last_rx = now;
    if (t_send >= warm_end) {
      if (measure_start == 0) measure_start = t_send;
      r.rtt.add_ns(now - t_send);
    }
    waiting = false;
    ++seq;
    if (now < end && r.rtt.count() < o.max_samples) send();
  });
  rclcpp::executors::SingleThreadedExecutor ex;
  ex.add_node(node);
  wait_matched(ex, *pub, *sub);
  const std::uint64_t t0 = mono_ns();
  warm_end = t0 + static_cast<std::uint64_t>(o.warmup * 1e9);
  end = warm_end + static_cast<std::uint64_t>(o.duration * 1e9);
  if (o.mode == "latency") {
    send();
    for (;;) {
      ex.spin_once(std::chrono::milliseconds(50));
      const std::uint64_t now = mono_ns();
      if (!waiting && (now >= end || r.rtt.count() >= o.max_samples)) break;
      if (waiting && now - t_send > 200'000'000) {  // lost or stuck: count and resend
        ++r.timeouts;
        ++seq;
        if (now >= end) break;
        send();
      }
    }
    r.measured_s = measure_start ? static_cast<double>(last_rx - measure_start) / 1e9 : 0;
  } else {
    for (std::uint64_t now = t0; now < end; now = mono_ns()) {
      put_u64(m.data.data(), seq++);
      put_u64(m.data.data() + 8, now);
      put_u64(m.data.data() + 16, warm_end);
      pub->publish(m);
    }
  }
  put_u64(m.data.data(), kStop);
  for (int i = 0; i < 20; ++i) {
    pub->publish(m);
    ex.spin_some(std::chrono::milliseconds(5));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return r;
}

double num(const char* v) {
  return std::strtod(v, nullptr);
}

}  // namespace

int main(int argc, char** argv) {
  Opts o;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string k = argv[i];
    const char* v = argv[i + 1];
    if (k == "--mode")
      o.mode = v;
    else if (k == "--size")
      o.size = static_cast<std::size_t>(num(v));
    else if (k == "--duration")
      o.duration = num(v);
    else if (k == "--warmup")
      o.warmup = num(v);
    else if (k == "--max-samples")
      o.max_samples = static_cast<std::size_t>(num(v));
    else if (k == "--cpu-a")
      o.cpu_a = static_cast<int>(num(v));
    else if (k == "--cpu-b")
      o.cpu_b = static_cast<int>(num(v));
    else if (k == "--rt-prio")
      o.rt_prio = static_cast<int>(num(v));
    else if (k == "--label")
      o.label = v;
    else if (k == "--csv")
      o.csv = v;
    else {
      std::fprintf(stderr, "unknown option %s\n", k.c_str());
      return 1;
    }
  }
  if (o.size < 24) o.size = 24;
  const std::string ping = "rtn_bench_" + std::to_string(::getpid()) + "_ping";
  const std::string pong = "rtn_bench_" + std::to_string(::getpid()) + "_pong";
  int res_pipe[2];
  if (::pipe(res_pipe) != 0) return 1;
  // Fork before rclcpp::init: each process gets its own context and DDS participant.
  const pid_t child = ::fork();
  if (child == 0) {
    ::close(res_pipe[0]);
    const int rt = apply_sched(o.cpu_b, o.rt_prio);  // DDS threads created later inherit it
    rclcpp::init(argc, argv, rclcpp::InitOptions(), rclcpp::SignalHandlerOptions::None);
    BResult r = run_b(o, ping, pong);
    r.rt_ok = rt;
    rclcpp::shutdown();
    if (::write(res_pipe[1], &r, sizeof r) != static_cast<ssize_t>(sizeof r)) ::_exit(1);
    ::_exit(0);
  }
  ::close(res_pipe[1]);
  const int rt_a = apply_sched(o.cpu_a, o.rt_prio);
  rclcpp::init(argc, argv, rclcpp::InitOptions(), rclcpp::SignalHandlerOptions::None);
  AResult ar = run_a(o, ping, pong);
  rclcpp::shutdown();
  BResult br;
  if (::read(res_pipe[0], &br, sizeof br) != static_cast<ssize_t>(sizeof br)) br.errors = 1;
  int status = 0;
  ::waitpid(child, &status, 0);

  const int rt_ok = (o.rt_prio > 0 && rt_a == 1 && br.rt_ok == 1) ? 1 : 0;
  double msgs_per_s = 0, mb_per_s = 0, loss_pct = 0, secs = 0;
  std::uint64_t msgs = 0, lost = 0;
  rtn::LatencySummary s;
  if (o.mode == "latency") {
    s = ar.rtt.summary();
    msgs = s.count;
    secs = ar.measured_s;
    msgs_per_s = secs > 0 ? static_cast<double>(msgs) / secs : 0;
    mb_per_s = msgs_per_s * static_cast<double>(o.size) / 1e6;
    lost = ar.timeouts;
  } else {
    msgs = br.msgs;
    lost = br.lost;
    secs = br.last_ns > br.first_ns ? static_cast<double>(br.last_ns - br.first_ns) / 1e9 : 0;
    msgs_per_s = secs > 0 ? static_cast<double>(msgs > 0 ? msgs - 1 : 0) / secs : 0;
    mb_per_s = secs > 0 ? static_cast<double>(br.bytes) / 1e6 / secs : 0;
    loss_pct = (msgs + lost) ? 100.0 * static_cast<double>(lost) / static_cast<double>(msgs + lost) : 0;
  }
  std::printf(
      "%s ros2 size=%zu rt=%d(ok=%d) cpus=%d,%d: %llu msgs in %.2f s, %.0f msg/s, %.1f MB/s, lost=%llu",
      o.mode.c_str(), o.size, o.rt_prio, rt_ok, o.cpu_a, o.cpu_b, static_cast<unsigned long long>(msgs), secs,
      msgs_per_s, mb_per_s, static_cast<unsigned long long>(lost));
  if (o.mode == "latency") {
    std::printf(", rtt p50=%.2f p99=%.2f p99.9=%.2f max=%.1f us", s.p50_us, s.p99_us, s.p999_us, s.max_us);
  }
  std::printf("\n");
  if (!o.csv.empty()) {
    const bool fresh = !std::ifstream(o.csv).good();
    std::ofstream f(o.csv, std::ios::app);
    if (fresh) {
      f << "label,transport,wait,mode,size,slot_size,rt_prio,rt_ok,cpu_a,cpu_b,seconds,msgs,msgs_per_s,mb_"
           "per_s,"
           "lost,loss_pct,rtt_min_us,rtt_p50_us,rtt_p90_us,rtt_p99_us,rtt_p999_us,rtt_max_us,errors\n";
    }
    char row[512];
    std::snprintf(
        row, sizeof row,
        "%s,ros2,-,%s,%zu,0,%d,%d,%d,%d,%.3f,%llu,%.1f,%.2f,%llu,%.4f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%llu",
        o.label.c_str(), o.mode.c_str(), o.size, o.rt_prio, rt_ok, o.cpu_a, o.cpu_b, secs,
        static_cast<unsigned long long>(msgs), msgs_per_s, mb_per_s, static_cast<unsigned long long>(lost),
        loss_pct, s.min_us, s.p50_us, s.p90_us, s.p99_us, s.p999_us, s.max_us,
        static_cast<unsigned long long>(br.errors));
    f << row << "\n";
  }
  return br.errors == 0 ? 0 : 3;
}
