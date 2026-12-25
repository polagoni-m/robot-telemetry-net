// rtn_loadgen: load generator and benchmark driver.
//
// TCP mode: N clients (spread over T threads, one epoll loop per thread) send
// ECHO_REQUEST frames to a running telemetry_server and time the replies.
//   --rate 0  closed loop: each client keeps --window requests in flight
//             (window 1 = ping-pong latency, larger windows = throughput)
//   --rate M  open loop: each client sends M msgs/s on a fixed schedule
//             (requests are never skipped; if the window is full the send is
//             delayed, and sends more than 1 ms behind schedule count as "late")
// Each request carries its send time (CLOCK_MONOTONIC_RAW) in its first 8 bytes,
// so RTT = receive time - embedded send time.
//
// UDP mode: one sender thread and one receiver thread on this host blast
// 64-byte telemetry packets; reports packets/s and loss. --batch > 1 uses
// sendmmsg/recvmmsg.
//
// CRC mode: single-core CRC-32 throughput over a --size buffer, to see how
// much of the per-byte server cost is checksumming.
#include <poll.h>
#include <sys/socket.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>

#include "args.hpp"
#include "rtn/byte_order.hpp"
#include "rtn/connection.hpp"
#include "rtn/crc32.hpp"
#include "rtn/event_loop.hpp"
#include "rtn/messages.hpp"
#include "rtn/seq.hpp"
#include "rtn/stats.hpp"
#include "rtn/telemetry.hpp"

using namespace rtn;

namespace {

void usage() {
  std::puts(
      "rtn_loadgen --mode tcp|udp|crc [options]\n"
      "TCP:  --host ADDR --port N --clients N --threads T --size BYTES (>= 8)\n"
      "      --rate MSGS_PER_S_PER_CLIENT (0 = closed loop) --window W\n"
      "      --duration S --warmup S --nodelay 0|1\n"
      "UDP:  --duration S --batch B --rate PPS (0 = as fast as possible) --rcvbuf BYTES\n"
      "CRC:  --size BYTES --duration S\n"
      "      --target ADDR:PORT (send only)  --listen ADDR:PORT (receive only)\n"
      "Both: --label TEXT --csv PATH (append one row; header written if the file is new)");
}

std::uint64_t sec_to_ns(double s) {
  return static_cast<std::uint64_t>(s * 1e9);
}

bool file_exists(const std::string& p) {
  return static_cast<bool>(std::ifstream(p));
}

void append_csv(const std::string& path, const std::string& header, const std::string& row) {
  if (path.empty()) return;
  const bool fresh = !file_exists(path);
  std::ofstream o(path, std::ios::app);
  if (fresh) o << header << "\n";
  o << row << "\n";
}

// ------------------------------------------------------------------- TCP mode

struct TcpOpts {
  std::string host;
  std::uint16_t port = 0;
  int clients = 1, threads = 1;
  std::size_t size = 64;
  double rate = 0;
  unsigned window = 1;
  double duration = 5, warmup = 1;
  bool nodelay = true;
};

struct WorkerResult {
  LatencyRecorder rtt;
  std::uint64_t replies = 0;  // replies received inside the measurement window
  std::uint64_t sent = 0;
  std::uint64_t late = 0;
  std::uint64_t errors = 0;
};

struct LgClient {
  std::unique_ptr<Connection> conn;
  EventLoop::Token token = 0;
  std::uint32_t interest = 0;
  bool ready = false;
  unsigned outstanding = 0;
  std::uint64_t next_send_ns = 0;
};

class TcpWorker {
 public:
  TcpWorker(const TcpOpts& o, int n, int first_id, std::atomic<int>& ready, std::atomic<std::uint64_t>& t0)
      : o_(o), n_(n), first_id_(first_id), ready_(ready), t0_(t0), payload_(o.size, 0x5A) {}

  void run() {
    const sockaddr_in addr = resolve_ipv4(o_.host, o_.port);
    clients_.resize(static_cast<std::size_t>(n_));
    for (int i = 0; i < n_; ++i) {
      LgClient& c = clients_[static_cast<std::size_t>(i)];
      Fd fd = tcp_connect_blocking(addr, 5000);
      set_nodelay(fd.get(), o_.nodelay);
      const int raw = fd.get();
      c.conn = std::make_unique<Connection>(std::move(fd), ConnLimits{});
      c.conn->send(MsgType::Hello,
                   Hello{static_cast<std::uint32_t>(first_id_ + i + 1), 0, "loadgen"}.encode());
      c.interest = EPOLLIN;
      c.token = loop_.add(raw, c.interest, [this, i](std::uint32_t ev) { on_event(i, ev); });
      flush(c);
    }
    // Handshake everything before the clock starts.
    int ready = 0;
    while (ready < n_) {
      loop_.run_once(10);
      ready = 0;
      for (auto& c : clients_) ready += c.ready ? 1 : 0;
    }
    ready_.fetch_add(1);
    while (t0_.load() == 0) loop_.run_once(1);

    const std::uint64_t t0 = t0_.load();
    measure_from_ = t0 + sec_to_ns(o_.warmup);
    end_ = measure_from_ + sec_to_ns(o_.duration);
    const std::uint64_t period = o_.rate > 0 ? static_cast<std::uint64_t>(1e9 / o_.rate) : 0;
    for (int i = 0; i < n_; ++i) {
      LgClient& c = clients_[static_cast<std::size_t>(i)];
      if (period == 0) {
        for (unsigned k = 0; k < o_.window; ++k) send_one(c);
      } else {
        // Stagger clients across one period so they do not fire in lockstep.
        c.next_send_ns = t0 + period * static_cast<std::uint64_t>(i) / static_cast<std::uint64_t>(n_);
      }
    }
    for (;;) {
      const std::uint64_t now = mono_ns();
      if (now >= end_) break;
      if (period != 0) {
        for (auto& c : clients_) {
          // A full window delays the send (the schedule slot is kept, so the
          // client catches up later); sends > 1 ms behind schedule count as late.
          while (c.next_send_ns <= now && c.outstanding < o_.window) {
            if (now - c.next_send_ns > 1'000'000ULL) ++res.late;
            send_one(c);
            c.next_send_ns += period;
          }
        }
      }
      loop_.run_once(period != 0 ? 0 : 1);
    }
    // Let in-flight replies land (not counted in throughput), then close.
    const std::uint64_t drain_end = mono_ns() + 1'000'000'000ULL;
    while (mono_ns() < drain_end) {
      unsigned left = 0;
      for (auto& c : clients_) left += c.outstanding;
      if (left == 0) break;
      loop_.run_once(5);
    }
    for (auto& c : clients_) {
      c.conn->send(MsgType::Bye, {});
      c.conn->flush();
      loop_.remove(c.token);
    }
  }

  WorkerResult res;

 private:
  void send_one(LgClient& c) {
    put_u64(payload_.data(), mono_ns());
    if (!c.conn->send(MsgType::EchoRequest, payload_)) {
      ++res.errors;
      return;
    }
    ++c.outstanding;
    ++res.sent;
    flush(c);
  }

  void flush(LgClient& c) {
    if (c.conn->flush() == IoStatus::Error) ++res.errors;
    const std::uint32_t want = EPOLLIN | (c.conn->wants_write() ? EPOLLOUT : 0U);
    if (want != c.interest) {
      loop_.modify(c.token, want);
      c.interest = want;
    }
  }

  void on_event(int i, std::uint32_t ev) {
    LgClient& c = clients_[static_cast<std::size_t>(i)];
    if ((ev & EPOLLOUT) != 0U) flush(c);
    if ((ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) == 0U) return;
    const IoStatus st = c.conn->read_available();
    Frame f;
    DecodeStatus ds;
    while ((ds = c.conn->next_frame(f)) == DecodeStatus::Frame) {
      if (f.type == MsgType::HelloAck) {
        c.ready = true;
      } else if (f.type == MsgType::EchoReply && f.payload.size() >= 8) {
        const std::uint64_t now = mono_ns();
        const std::uint64_t sent_at = get_u64(f.payload.data());
        if (c.outstanding > 0) --c.outstanding;
        if (sent_at >= measure_from_ && now <= end_ && measure_from_ != 0) {
          res.rtt.add_ns(now - sent_at);
          ++res.replies;
        }
        // Closed loop: replace the completed request immediately.
        if (o_.rate <= 0 && measure_from_ != 0 && now < end_) send_one(c);
      } else if (f.type == MsgType::Error) {
        ++res.errors;
      }
    }
    if (ds == DecodeStatus::Error || st == IoStatus::Error || st == IoStatus::Eof) {
      ++res.errors;
      loop_.remove(c.token);
    }
  }

  const TcpOpts& o_;
  int n_;
  int first_id_;
  std::atomic<int>& ready_;
  std::atomic<std::uint64_t>& t0_;
  std::vector<std::uint8_t> payload_;
  EventLoop loop_;
  std::vector<LgClient> clients_;
  std::uint64_t measure_from_ = 0;
  std::uint64_t end_ = 0;
};

int run_tcp(const tools::Args& a) {
  TcpOpts o;
  o.host = a.str("host", "127.0.0.1");
  o.port = static_cast<std::uint16_t>(a.num("port", 47100));
  o.clients = static_cast<int>(a.num("clients", 1));
  o.threads = static_cast<int>(a.num("threads", 1));
  o.size = static_cast<std::size_t>(a.num("size", 64));
  o.rate = a.real("rate", 0);
  o.window = static_cast<unsigned>(a.num("window", 1));
  o.duration = a.real("duration", 5);
  o.warmup = a.real("warmup", 1);
  o.nodelay = a.num("nodelay", 1) != 0;
  const std::string label = a.str("label", "");
  const std::string csv = a.str("csv", "");
  a.check_unknown();
  if (o.size < 8) o.size = 8;
  if (o.threads > o.clients) o.threads = o.clients;
  if (o.window == 0) o.window = 1;

  std::atomic<int> ready{0};
  std::atomic<std::uint64_t> t0{0};
  std::vector<std::unique_ptr<TcpWorker>> workers;
  std::vector<std::thread> threads;
  int assigned = 0;
  for (int t = 0; t < o.threads; ++t) {
    const int n = o.clients / o.threads + (t < o.clients % o.threads ? 1 : 0);
    workers.push_back(std::make_unique<TcpWorker>(o, n, assigned, ready, t0));
    assigned += n;
  }
  std::atomic<bool> failed{false};
  threads.reserve(workers.size());
  for (auto& w : workers) {
    threads.emplace_back([&w, &failed] {
      try {
        w->run();
      } catch (const std::exception& e) {
        std::fprintf(stderr, "worker: %s\n", e.what());
        failed = true;
      }
    });
  }
  while (ready.load() < o.threads && !failed) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  t0 = mono_ns();
  for (auto& th : threads) th.join();
  if (failed) return 1;

  WorkerResult total;
  for (auto& w : workers) {
    total.rtt.merge(w->res.rtt);
    total.replies += w->res.replies;
    total.sent += w->res.sent;
    total.late += w->res.late;
    total.errors += w->res.errors;
  }
  const LatencySummary s = total.rtt.summary();
  const double mps = static_cast<double>(total.replies) / o.duration;
  const double mbps = mps * static_cast<double>(o.size) / 1e6;
  std::printf(
      "tcp clients=%d threads=%d size=%zu rate=%.0f window=%u nodelay=%d: %.0f msg/s, %.2f MB/s, "
      "rtt p50=%.1f us p90=%.1f us p99=%.1f us p99.9=%.1f us max=%.1f us, late=%llu errors=%llu\n",
      o.clients, o.threads, o.size, o.rate, o.window, o.nodelay ? 1 : 0, mps, mbps, s.p50_us, s.p90_us,
      s.p99_us, s.p999_us, s.max_us, static_cast<unsigned long long>(total.late),
      static_cast<unsigned long long>(total.errors));
  char row[512];
  std::snprintf(row, sizeof row,
                "%s,tcp,%d,%d,%zu,%.1f,%u,%.1f,%d,%llu,%.1f,%.3f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,%llu",
                label.c_str(), o.clients, o.threads, o.size, o.rate, o.window, o.duration, o.nodelay ? 1 : 0,
                static_cast<unsigned long long>(total.replies), mps, mbps, s.min_us, s.p50_us, s.p90_us,
                s.p99_us, s.p999_us, s.max_us, static_cast<unsigned long long>(total.late),
                static_cast<unsigned long long>(total.errors));
  append_csv(csv,
             "label,mode,clients,threads,size,rate_per_client,window,duration_s,nodelay,msgs,msgs_per_s,"
             "mb_per_s,rtt_min_us,rtt_p50_us,rtt_p90_us,rtt_p99_us,rtt_p999_us,rtt_max_us,late,errors",
             row);
  return total.errors == 0 ? 0 : 3;
}

// ------------------------------------------------------------------- UDP mode

struct UdpCounts {
  std::uint64_t sent = 0, send_errors = 0;
};

UdpCounts udp_send(const sockaddr_in& dest, double seconds, double rate, int batch) {
  Fd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));  // blocking sender
  if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&dest), sizeof dest) < 0)
    throw std::runtime_error("udp connect failed");
  UdpCounts c;
  std::vector<Packet> pkts(static_cast<std::size_t>(batch));
  std::vector<iovec> iov(static_cast<std::size_t>(batch));
  std::vector<mmsghdr> msgs(static_cast<std::size_t>(batch));
  TelemetrySample s;
  std::uint32_t seq = 0;
  const std::uint64_t start = mono_ns();
  const std::uint64_t end = start + sec_to_ns(seconds);
  const double ns_per_pkt = rate > 0 ? 1e9 / rate : 0;
  for (std::uint64_t now = start; now < end; now = mono_ns()) {
    if (ns_per_pkt > 0) {
      const auto due = static_cast<std::uint64_t>(static_cast<double>(now - start) / ns_per_pkt);
      if (c.sent + c.send_errors >= due) continue;  // ahead of schedule: spin
    }
    for (int i = 0; i < batch; ++i) {
      s.seq = seq++;
      s.t_send_ns = now;
      pkts[static_cast<std::size_t>(i)] = encode_telemetry(s);
    }
    if (batch == 1) {
      if (::send(fd.get(), pkts[0].data(), pkts[0].size(), 0) == static_cast<ssize_t>(kTelemetryPacketSize)) {
        ++c.sent;
      } else {
        ++c.send_errors;
      }
      continue;
    }
    for (int i = 0; i < batch; ++i) {
      const auto k = static_cast<std::size_t>(i);
      iov[k] = iovec{pkts[k].data(), pkts[k].size()};
      msgs[k] = mmsghdr{};
      msgs[k].msg_hdr.msg_iov = &iov[k];
      msgs[k].msg_hdr.msg_iovlen = 1;
    }
    const int n = ::sendmmsg(fd.get(), msgs.data(), static_cast<unsigned>(batch), 0);
    if (n > 0) c.sent += static_cast<std::uint64_t>(n);
    c.send_errors += static_cast<std::uint64_t>(batch - std::max(n, 0));
  }
  return c;
}

struct UdpRecvResult {
  SeqStats seq;
  std::uint64_t bad = 0;
  std::uint64_t first_ns = 0, last_ns = 0;
};

UdpRecvResult udp_receive(int fd, std::atomic<bool>& stop, int batch) {
  UdpRecvResult r;
  SeqTracker tracker(1 << 16);
  const auto nb = static_cast<std::size_t>(std::max(batch, 1));
  std::vector<Packet> bufs(nb);
  std::vector<iovec> iov(nb);
  std::vector<mmsghdr> msgs(nb);
  for (std::size_t k = 0; k < nb; ++k) {
    iov[k] = iovec{bufs[k].data(), bufs[k].size()};
    msgs[k] = mmsghdr{};
    msgs[k].msg_hdr.msg_iov = &iov[k];
    msgs[k].msg_hdr.msg_iovlen = 1;
  }
  while (!stop.load(std::memory_order_relaxed)) {
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, 50) <= 0) continue;
    const int n = ::recvmmsg(fd, msgs.data(), static_cast<unsigned>(nb), MSG_DONTWAIT, nullptr);
    if (n <= 0) continue;
    const std::uint64_t now = mono_ns();
    if (r.first_ns == 0) r.first_ns = now;
    r.last_ns = now;
    for (int i = 0; i < n; ++i) {
      const auto k = static_cast<std::size_t>(i);
      auto s = decode_telemetry(bufs[k].data(), msgs[k].msg_len);
      if (!s) {
        ++r.bad;
        continue;
      }
      tracker.on_packet(s->seq);
    }
  }
  r.seq = tracker.stats();
  return r;
}

int run_udp(const tools::Args& a) {
  const double seconds = a.real("duration", 3);
  const int batch = static_cast<int>(std::max<long long>(1, a.num("batch", 1)));
  const double rate = a.real("rate", 0);
  const int rcvbuf = static_cast<int>(a.num("rcvbuf", 8 << 20));
  const std::string target = a.str("target", "");
  const std::string listen = a.str("listen", "");
  const std::string label = a.str("label", "");
  const std::string csv = a.str("csv", "");
  a.check_unknown();

  auto split = [](const std::string& hp) {
    const auto c = hp.rfind(':');
    return resolve_ipv4(hp.substr(0, c), static_cast<std::uint16_t>(std::stoi(hp.substr(c + 1))));
  };

  if (!target.empty()) {  // sender only
    const UdpCounts c = udp_send(split(target), seconds, rate, batch);
    std::printf("udp send-only: sent=%llu errors=%llu (%.0f pps)\n", static_cast<unsigned long long>(c.sent),
                static_cast<unsigned long long>(c.send_errors), static_cast<double>(c.sent) / seconds);
    return 0;
  }

  const std::string bind_host = listen.empty() ? "127.0.0.1" : listen.substr(0, listen.rfind(':'));
  const auto bind_port = listen.empty()
                             ? std::uint16_t{0}
                             : static_cast<std::uint16_t>(std::stoi(listen.substr(listen.rfind(':') + 1)));
  Fd rfd = udp_bind(bind_host, bind_port);
  set_buffer_sizes(rfd.get(), 0, rcvbuf);
  int actual = 0;
  socklen_t len = sizeof actual;
  ::getsockopt(rfd.get(), SOL_SOCKET, SO_RCVBUF, &actual, &len);
  std::atomic<bool> stop{false};
  UdpRecvResult rr;
  std::thread receiver([&] { rr = udp_receive(rfd.get(), stop, batch); });

  UdpCounts c;
  if (listen.empty()) {
    c = udp_send(resolve_ipv4("127.0.0.1", local_port(rfd.get())), seconds, rate, batch);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  } else {
    std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<long>(seconds * 1000)));
  }
  stop = true;
  receiver.join();

  const double send_pps = static_cast<double>(c.sent) / seconds;
  const double rx_span =
      rr.last_ns > rr.first_ns ? static_cast<double>(rr.last_ns - rr.first_ns) / 1e9 : seconds;
  const double recv_pps = static_cast<double>(rr.seq.unique) / rx_span;
  const std::uint64_t lost = listen.empty() && c.sent >= rr.seq.unique ? c.sent - rr.seq.unique : rr.seq.lost;
  const double loss_pct = c.sent > 0 ? 100.0 * static_cast<double>(lost) / static_cast<double>(c.sent) : 0;
  std::printf(
      "udp batch=%d rate=%.0f rcvbuf=%d: sent=%llu (%.0f pps) received=%llu (%.0f pps) lost=%llu (%.3f%%) "
      "reordered=%llu dup=%llu bad=%llu\n",
      batch, rate, actual, static_cast<unsigned long long>(c.sent), send_pps,
      static_cast<unsigned long long>(rr.seq.unique), recv_pps, static_cast<unsigned long long>(lost),
      loss_pct, static_cast<unsigned long long>(rr.seq.reordered),
      static_cast<unsigned long long>(rr.seq.duplicates), static_cast<unsigned long long>(rr.bad));
  char row[400];
  std::snprintf(row, sizeof row, "%s,udp,%d,%.0f,%d,%.1f,%llu,%llu,%llu,%.4f,%llu,%llu,%.0f,%.0f,%llu",
                label.c_str(), batch, rate, actual, seconds, static_cast<unsigned long long>(c.sent),
                static_cast<unsigned long long>(rr.seq.unique), static_cast<unsigned long long>(lost),
                loss_pct, static_cast<unsigned long long>(rr.seq.reordered),
                static_cast<unsigned long long>(rr.seq.duplicates), send_pps, recv_pps,
                static_cast<unsigned long long>(c.send_errors));
  append_csv(csv,
             "label,mode,batch,rate_pps,rcvbuf,duration_s,sent,received,lost,loss_pct,reordered,duplicates,"
             "send_pps,recv_pps,send_errors",
             row);
  return 0;
}

// ------------------------------------------------------------------- CRC mode

int run_crc(const tools::Args& a) {
  const auto size = static_cast<std::size_t>(a.num("size", 65536));
  const double seconds = a.real("duration", 2);
  const std::string label = a.str("label", "");
  const std::string csv = a.str("csv", "");
  a.check_unknown();
  std::vector<std::uint8_t> buf(size);
  for (std::size_t i = 0; i < size; ++i) buf[i] = static_cast<std::uint8_t>(i * 131U);
  std::uint32_t sink = 0;
  std::uint64_t bytes = 0;
  const std::uint64_t start = mono_ns();
  const std::uint64_t end = start + sec_to_ns(seconds);
  std::uint64_t now = start;
  while (now < end) {
    for (int i = 0; i < 16; ++i) sink ^= crc32(buf.data(), buf.size());
    bytes += 16 * size;
    now = mono_ns();
  }
  const double mbps = static_cast<double>(bytes) / (static_cast<double>(now - start) / 1e9) / 1e6;
  std::printf("crc32 size=%zu: %.1f MB/s (checksum %08x)\n", size, mbps, sink);
  char row[128];
  std::snprintf(row, sizeof row, "%s,crc,%zu,%.1f,%.1f", label.c_str(), size, seconds, mbps);
  append_csv(csv, "label,mode,size,duration_s,mb_per_s", row);
  return 0;
}

}  // namespace

int main(int argc, char** argv) try {
  tools::Args a(argc, argv);
  if (a.help()) {
    usage();
    return 0;
  }
  const std::string mode = a.str("mode", "tcp");
  if (mode == "tcp") return run_tcp(a);
  if (mode == "udp") return run_udp(a);
  if (mode == "crc") return run_crc(a);
  std::fprintf(stderr, "unknown --mode %s\n", mode.c_str());
  return 1;
} catch (const std::exception& e) {
  std::fprintf(stderr, "rtn_loadgen: %s\n", e.what());
  return 1;
}
