// rtn_ipc_bench: same-host IPC latency and throughput, two processes.
//
// The tool forks: process A (parent) drives, process B (child) answers or
// sinks. Transports:
//   shm  two Spsc shared-memory topics (A->B, B->A); --wait futex|busypoll
//   tcp  one loopback TCP connection, TCP_NODELAY, blocking sockets, rtn's
//        20-byte frame header in front of every message
//   udp  two connected loopback UDP sockets, one datagram per message
//        (header + payload must fit in 65,507 bytes)
// CRC is not computed on any path, so the numbers are transport cost only.
//
// --mode latency     ping-pong: A sends, B echoes, A records the round trip
//                    (CLOCK_MONOTONIC_RAW stamped in the payload). One in flight.
// --mode throughput  A streams as fast as the transport accepts; B counts
//                    messages and bytes and reports loss (only UDP can lose).
//
// Warm-up: everything sent in the first --warmup seconds is discarded. Each
// run appends one CSV row. --cpu-a/--cpu-b pin the processes, --rt-prio N
// asks for SCHED_FIFO priority N (plus mlockall); whether that worked is
// recorded in the rt_ok column.
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "args.hpp"
#include "rtn/byte_order.hpp"
#include "rtn/frame.hpp"
#include "rtn/shm.hpp"
#include "rtn/socket.hpp"
#include "rtn/stats.hpp"

using namespace rtn;

namespace {

constexpr std::uint64_t kStop = UINT64_MAX;
constexpr std::size_t kMinSize = 24;  // seq, t_send, warm_end
constexpr std::size_t kUdpMax = 65507;

struct Opts {
  std::string transport = "shm";
  std::string wait = "futex";
  std::string mode = "latency";
  std::size_t size = 64;
  std::size_t slot_size = 0;  // shm: 0 = one slot per message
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

// ---------------------------------------------------------------- channels

class Channel {
 public:
  virtual ~Channel() = default;
  virtual void send(const std::vector<std::uint8_t>& m) = 0;
  /// false on timeout or end of stream
  virtual bool recv(std::vector<std::uint8_t>& m, std::int64_t timeout_ns) = 0;
};

shm::TopicConfig shm_config(const Opts& o, std::size_t slots) {
  shm::TopicConfig cfg;
  cfg.kind = shm::RingKind::Spsc;
  cfg.slot_count = static_cast<std::uint32_t>(slots);
  cfg.slot_payload = static_cast<std::uint32_t>(o.slot_size != 0 ? o.slot_size : o.size);
  return cfg;
}

shm::WaitConfig shm_wait(const Opts& o) {
  return shm::WaitConfig{o.wait == "busypoll" ? shm::WaitMode::BusyPoll : shm::WaitMode::Futex, 0};
}

class ShmChannel : public Channel {
 public:
  ShmChannel(const std::string& out_topic, const std::string& in_topic, const Opts& o, std::size_t slots)
      : pub_(std::make_unique<shm::ShmPublisher>(out_topic, shm_config(o, slots), shm_wait(o))),
        sub_(std::make_unique<shm::ShmSubscriber>(in_topic, shm_wait(o), 10000)) {}
  void send(const std::vector<std::uint8_t>& m) override {
    if (pub_->publish(m, -1) != shm::PublishResult::Ok) throw std::runtime_error("shm publish failed");
  }
  bool recv(std::vector<std::uint8_t>& m, std::int64_t timeout_ns) override {
    shm::MessageInfo info;
    return sub_->receive(m, info, timeout_ns) == shm::RecvStatus::Message;
  }

 private:
  std::unique_ptr<shm::ShmPublisher> pub_;
  std::unique_ptr<shm::ShmSubscriber> sub_;
};

class TcpChannel : public Channel {
 public:
  explicit TcpChannel(Fd fd) : fd_(std::move(fd)) { set_nodelay(fd_.get(), true); }
  void send(const std::vector<std::uint8_t>& m) override {
    std::uint8_t h[kFrameHeaderSize] = {};
    put_u16(h, kFrameMagic);
    h[2] = kProtocolVersion;
    h[3] = static_cast<std::uint8_t>(MsgType::EchoRequest);
    put_u32(h + 8, seq_++);
    put_u32(h + 12, static_cast<std::uint32_t>(m.size()));
    // crc32 field left 0: this benchmark measures the transport, not the CRC.
    iovec iov[2] = {{h, sizeof h}, {const_cast<std::uint8_t*>(m.data()), m.size()}};
    std::size_t total = sizeof h + m.size(), done = 0;
    while (done < total) {
      iovec cur[2];
      int n = 0;
      std::size_t skip = done;
      for (const iovec& v : iov) {
        if (skip >= v.iov_len) {
          skip -= v.iov_len;
          continue;
        }
        cur[n++] = iovec{static_cast<std::uint8_t*>(v.iov_base) + skip, v.iov_len - skip};
        skip = 0;
      }
      msghdr mh{};
      mh.msg_iov = cur;
      mh.msg_iovlen = static_cast<std::size_t>(n);
      const ssize_t w = ::sendmsg(fd_.get(), &mh, MSG_NOSIGNAL);
      if (w < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("tcp send failed");
      }
      done += static_cast<std::size_t>(w);
    }
  }
  bool recv(std::vector<std::uint8_t>& m, std::int64_t /*timeout_ns*/) override {
    std::uint8_t h[kFrameHeaderSize];
    if (!read_exact(h, sizeof h)) return false;
    m.resize(get_u32(h + 12));
    return read_exact(m.data(), m.size());
  }

 private:
  bool read_exact(std::uint8_t* p, std::size_t n) {
    while (n > 0) {
      const ssize_t r = ::recv(fd_.get(), p, n, MSG_WAITALL);
      if (r == 0) return false;
      if (r < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      p += r;
      n -= static_cast<std::size_t>(r);
    }
    return true;
  }
  Fd fd_;
  std::uint32_t seq_ = 0;
};

class UdpChannel : public Channel {
 public:
  explicit UdpChannel(Fd fd) : fd_(std::move(fd)), buf_(65536) {}
  void send(const std::vector<std::uint8_t>& m) override {
    std::uint8_t h[kFrameHeaderSize] = {};
    put_u16(h, kFrameMagic);
    h[2] = kProtocolVersion;
    h[3] = static_cast<std::uint8_t>(MsgType::EchoRequest);
    put_u32(h + 8, seq_++);
    put_u32(h + 12, static_cast<std::uint32_t>(m.size()));
    iovec iov[2] = {{h, sizeof h}, {const_cast<std::uint8_t*>(m.data()), m.size()}};
    msghdr mh{};
    mh.msg_iov = iov;
    mh.msg_iovlen = 2;
    while (::sendmsg(fd_.get(), &mh, 0) < 0) {
      if (errno == ENOBUFS || errno == EAGAIN || errno == EINTR) continue;  // blocking socket: rare
      ++send_errors;
      return;
    }
  }
  bool recv(std::vector<std::uint8_t>& m, std::int64_t timeout_ns) override {
    timeval tv{};
    const std::int64_t t = timeout_ns < 0 ? 0 : std::max<std::int64_t>(timeout_ns, 1000);
    tv.tv_sec = static_cast<time_t>(t / 1'000'000'000);
    tv.tv_usec = static_cast<suseconds_t>((t % 1'000'000'000) / 1000);
    if (t != last_timeout_) {
      ::setsockopt(fd_.get(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
      last_timeout_ = t;
    }
    const ssize_t n = ::recv(fd_.get(), buf_.data(), buf_.size(), 0);
    if (n < static_cast<ssize_t>(kFrameHeaderSize)) return false;
    m.assign(buf_.begin() + kFrameHeaderSize, buf_.begin() + n);
    return true;
  }
  std::uint64_t send_errors = 0;

 private:
  Fd fd_;
  std::vector<std::uint8_t> buf_;
  std::uint32_t seq_ = 0;
  std::int64_t last_timeout_ = -2;
};

// ------------------------------------------------------------------ helpers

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

void write_all_fd(int fd, const void* p, std::size_t n) {
  const auto* b = static_cast<const std::uint8_t*>(p);
  while (n > 0) {
    const ssize_t w = ::write(fd, b, n);
    if (w <= 0) {
      if (w < 0 && errno == EINTR) continue;
      return;
    }
    b += w;
    n -= static_cast<std::size_t>(w);
  }
}

bool read_all_fd(int fd, void* p, std::size_t n) {
  auto* b = static_cast<std::uint8_t*>(p);
  while (n > 0) {
    const ssize_t r = ::read(fd, b, n);
    if (r <= 0) {
      if (r < 0 && errno == EINTR) continue;
      return false;
    }
    b += r;
    n -= static_cast<std::size_t>(r);
  }
  return true;
}

std::size_t shm_slots(const Opts& o) {
  const std::size_t per = o.slot_size != 0 ? o.slot_size : o.size;
  const std::size_t frags = (o.size + per - 1) / per;
  std::size_t n = 8;
  if (o.mode != "latency") {
    while (n * per < (2U << 20) && n < 4096) n *= 2;  // about 2 MiB of slots for streaming
  }
  while (n < 4 * frags) n *= 2;  // room for several fragmented messages
  return n;
}

// -------------------------------------------------------------- B (child)

BResult run_b(Channel& ch, const Opts& o) {
  BResult r;
  std::vector<std::uint8_t> m;
  std::uint64_t expect = 0;
  bool counting = false;
  for (;;) {
    if (!ch.recv(m, 1'000'000'000)) {
      if (::getppid() == 1) break;  // driver gone
      if (o.transport == "tcp") break;
      continue;
    }
    if (m.size() < kMinSize) continue;
    const std::uint64_t seq = get_u64(m.data());
    if (seq == kStop) break;
    if (o.mode == "latency") {
      ch.send(m);
      continue;
    }
    const std::uint64_t now = mono_ns();
    const std::uint64_t t_send = get_u64(m.data() + 8);
    const std::uint64_t warm_end = get_u64(m.data() + 16);
    if (t_send < warm_end) continue;
    if (!counting) {
      counting = true;
      r.first_ns = now;
      expect = seq;
    }
    if (seq > expect) r.lost += seq - expect;
    if (seq >= expect) expect = seq + 1;
    ++r.msgs;
    r.bytes += m.size();
    r.last_ns = now;
  }
  return r;
}

// --------------------------------------------------------------- A (parent)

struct AResult {
  LatencyRecorder rtt;
  std::uint64_t sent = 0, timeouts = 0;
  double measured_s = 0;
};

AResult run_a(Channel& ch, const Opts& o) {
  AResult r;
  r.rtt.reserve(std::min<std::size_t>(o.max_samples, 4'000'000));
  std::vector<std::uint8_t> m(o.size, 0x5A), reply;
  const std::uint64_t t0 = mono_ns();
  const std::uint64_t warm_end = t0 + static_cast<std::uint64_t>(o.warmup * 1e9);
  const std::uint64_t end = warm_end + static_cast<std::uint64_t>(o.duration * 1e9);
  put_u64(m.data() + 16, warm_end);
  std::uint64_t seq = 0, measure_start = 0, now = t0;
  if (o.mode == "latency") {
    while (now < end && r.rtt.count() < o.max_samples) {
      const std::uint64_t t_send = mono_ns();
      put_u64(m.data(), seq);
      put_u64(m.data() + 8, t_send);
      ch.send(m);
      ++r.sent;
      bool got = false;
      // UDP can lose a datagram: give up on it after 100 ms; ignore stale replies.
      while (ch.recv(reply, 100'000'000)) {
        if (reply.size() >= kMinSize && get_u64(reply.data()) == seq) {
          got = true;
          break;
        }
      }
      now = mono_ns();
      if (!got) {
        ++r.timeouts;
      } else if (t_send >= warm_end) {
        if (measure_start == 0) measure_start = t_send;
        r.rtt.add_ns(now - t_send);
      }
      ++seq;
    }
    r.measured_s = measure_start ? static_cast<double>(now - measure_start) / 1e9 : 0;
  } else {
    while (now < end) {
      now = mono_ns();
      put_u64(m.data(), seq++);
      put_u64(m.data() + 8, now);
      ch.send(m);
      ++r.sent;
    }
  }
  put_u64(m.data(), kStop);
  const int stops = o.transport == "udp" ? 50 : 1;
  for (int i = 0; i < stops; ++i) ch.send(m);
  return r;
}

void usage() {
  std::puts(
      "rtn_ipc_bench --transport shm|tcp|udp [--wait futex|busypoll] --mode latency|throughput\n"
      "  --size BYTES (>= 24) [--slot-size BYTES (shm fragment size)] --duration S --warmup S\n"
      "  [--max-samples N] [--cpu-a N --cpu-b N] [--rt-prio N (SCHED_FIFO)] --label TEXT --csv PATH");
}

}  // namespace

int main(int argc, char** argv) {
  Opts o;
  try {
    const tools::Args a(argc, argv);
    if (a.help()) {
      usage();
      return 0;
    }
    o.transport = a.str("transport", o.transport);
    o.wait = a.str("wait", o.wait);
    o.mode = a.str("mode", o.mode);
    o.size = static_cast<std::size_t>(a.num("size", 64));
    o.slot_size = static_cast<std::size_t>(a.num("slot-size", 0));
    o.duration = a.real("duration", o.duration);
    o.warmup = a.real("warmup", o.warmup);
    o.max_samples = static_cast<std::size_t>(a.num("max-samples", static_cast<long long>(o.max_samples)));
    o.cpu_a = static_cast<int>(a.num("cpu-a", -1));
    o.cpu_b = static_cast<int>(a.num("cpu-b", -1));
    o.rt_prio = static_cast<int>(a.num("rt-prio", 0));
    o.label = a.str("label", "");
    o.csv = a.str("csv", "");
    a.check_unknown();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "rtn_ipc_bench: %s\n", e.what());
    return 1;
  }
  if (o.size < kMinSize) o.size = kMinSize;
  if (o.transport == "udp" && o.size + kFrameHeaderSize > kUdpMax) {
    std::fprintf(stderr, "rtn_ipc_bench: %zu B does not fit in one UDP datagram (max %zu B payload)\n",
                 o.size, kUdpMax - kFrameHeaderSize);
    return 4;
  }
  if (o.transport != "shm") o.wait = "-";

  // Transport setup that must happen before fork.
  Fd listener, ua, ub;
  std::uint16_t tcp_port = 0;
  if (o.transport == "tcp") {
    listener = tcp_listen("127.0.0.1", 0);
    tcp_port = local_port(listener.get());
  } else if (o.transport == "udp") {
    ua = udp_bind("127.0.0.1", 0);
    ub = udp_bind("127.0.0.1", 0);
    const sockaddr_in aa = resolve_ipv4("127.0.0.1", local_port(ua.get()));
    const sockaddr_in ba = resolve_ipv4("127.0.0.1", local_port(ub.get()));
    if (::connect(ua.get(), reinterpret_cast<const sockaddr*>(&ba), sizeof ba) != 0 ||
        ::connect(ub.get(), reinterpret_cast<const sockaddr*>(&aa), sizeof aa) != 0) {
      std::perror("udp connect");
      return 1;
    }
    // udp_bind may return non-blocking sockets; the benchmark uses blocking I/O.
    for (int fd : {ua.get(), ub.get()}) {
      const int fl = ::fcntl(fd, F_GETFL);
      ::fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    }
    set_buffer_sizes(ua.get(), 4 << 20, 4 << 20);
    set_buffer_sizes(ub.get(), 4 << 20, 4 << 20);
  } else if (o.transport != "shm") {
    std::fprintf(stderr, "unknown transport %s\n", o.transport.c_str());
    return 1;
  }
  const std::string t_ab = "bench_" + std::to_string(::getpid()) + "_ab";
  const std::string t_ba = "bench_" + std::to_string(::getpid()) + "_ba";

  int res_pipe[2];
  if (::pipe(res_pipe) != 0) return 1;
  const pid_t child = ::fork();
  if (child < 0) return 1;
  if (child == 0) {
    ::close(res_pipe[0]);
    BResult r;
    r.rt_ok = apply_sched(o.cpu_b, o.rt_prio);
    try {
      std::unique_ptr<Channel> ch;
      if (o.transport == "shm") {
        ch = std::make_unique<ShmChannel>(t_ba, t_ab, o, shm_slots(o));
      } else if (o.transport == "tcp") {
        int fd = -1;
        while ((fd = ::accept(listener.get(), nullptr, nullptr)) < 0 && (errno == EAGAIN || errno == EINTR)) {
          ::usleep(1000);
        }
        if (fd < 0) throw std::runtime_error("accept failed");
        const int fl = ::fcntl(fd, F_GETFL);
        ::fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        ch = std::make_unique<TcpChannel>(Fd(fd));
      } else {
        ua.reset();
        ch = std::make_unique<UdpChannel>(std::move(ub));
      }
      const int rt = r.rt_ok;
      r = run_b(*ch, o);
      r.rt_ok = rt;
    } catch (const std::exception& e) {
      std::fprintf(stderr, "B: %s\n", e.what());
      r.errors = 1;
    }
    write_all_fd(res_pipe[1], &r, sizeof r);
    ::_exit(0);
  }
  ::close(res_pipe[1]);
  const int rt_a = apply_sched(o.cpu_a, o.rt_prio);
  AResult ar;
  BResult br;
  int rc = 0;
  try {
    std::unique_ptr<Channel> ch;
    if (o.transport == "shm") {
      ch = std::make_unique<ShmChannel>(t_ab, t_ba, o, shm_slots(o));
    } else if (o.transport == "tcp") {
      listener.reset();
      Fd fd = tcp_connect_blocking(resolve_ipv4("127.0.0.1", tcp_port), 5000);
      const int fl = ::fcntl(fd.get(), F_GETFL);
      ::fcntl(fd.get(), F_SETFL, fl & ~O_NONBLOCK);
      ch = std::make_unique<TcpChannel>(std::move(fd));
    } else {
      ub.reset();
      ch = std::make_unique<UdpChannel>(std::move(ua));
    }
    ar = run_a(*ch, o);
    if (o.transport == "udp") {
      // The STOP datagrams can be dropped by a full receive buffer: repeat until B reports.
      std::vector<std::uint8_t> stop(o.size, 0);
      put_u64(stop.data(), kStop);
      for (int i = 0; i < 100; ++i) {
        pollfd p{res_pipe[0], POLLIN, 0};
        if (::poll(&p, 1, 100) > 0) break;
        ch->send(stop);
      }
    }
    if (!read_all_fd(res_pipe[0], &br, sizeof br)) br.errors = 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "A: %s\n", e.what());
    rc = 1;
  }
  int status = 0;
  ::waitpid(child, &status, 0);
  shm::unlink_topic(t_ab);
  shm::unlink_topic(t_ba);
  if (rc != 0) return rc;

  const int rt_ok = (o.rt_prio > 0 && rt_a == 1 && br.rt_ok == 1) ? 1 : 0;
  double msgs_per_s = 0, mb_per_s = 0, loss_pct = 0, secs = 0;
  std::uint64_t msgs = 0, lost = 0;
  LatencySummary s;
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
      "%s %s/%s size=%zu rt=%d(ok=%d) cpus=%d,%d: %llu msgs in %.2f s, %.0f msg/s, %.1f MB/s, lost=%llu",
      o.mode.c_str(), o.transport.c_str(), o.wait.c_str(), o.size, o.rt_prio, rt_ok, o.cpu_a, o.cpu_b,
      static_cast<unsigned long long>(msgs), secs, msgs_per_s, mb_per_s,
      static_cast<unsigned long long>(lost));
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
        "%s,%s,%s,%s,%zu,%zu,%d,%d,%d,%d,%.3f,%llu,%.1f,%.2f,%llu,%.4f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%llu",
        o.label.c_str(), o.transport.c_str(), o.wait.c_str(), o.mode.c_str(), o.size, o.slot_size, o.rt_prio,
        rt_ok, o.cpu_a, o.cpu_b, secs, static_cast<unsigned long long>(msgs), msgs_per_s, mb_per_s,
        static_cast<unsigned long long>(lost), loss_pct, s.min_us, s.p50_us, s.p90_us, s.p99_us, s.p999_us,
        s.max_us, static_cast<unsigned long long>(br.errors));
    f << row << "\n";
  }
  return br.errors == 0 ? 0 : 3;
}
