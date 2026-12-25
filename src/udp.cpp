#include "rtn/udp.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <stdexcept>
#include <system_error>

namespace rtn {
namespace {

[[noreturn]] void throw_errno(const char* what) {
  throw std::system_error(errno, std::generic_category(), what);
}

in_addr parse_addr(const std::string& s) {
  in_addr a{};
  if (::inet_pton(AF_INET, s.c_str(), &a) != 1) throw std::runtime_error("bad IPv4 address: " + s);
  return a;
}

}  // namespace

// ---------------------------------------------------------------- publisher

TelemetryPublisher::TelemetryPublisher(const std::string& bind_addr, std::uint16_t port)
    : fd_(udp_bind(bind_addr, port)) {}

void TelemetryPublisher::add_subscriber(std::uint64_t key, const sockaddr_in& dest) {
  subs_[key] = dest;
}

void TelemetryPublisher::remove_subscriber(std::uint64_t key) {
  subs_.erase(key);
}

void TelemetryPublisher::publish(TelemetrySample sample) {
  sample.seq = seq_++;
  sample.t_send_ns = mono_ns();
  const Packet p = encode_telemetry(sample);
  for (const auto& kv : subs_) {
    const ssize_t n = ::sendto(fd_.get(), p.data(), p.size(), 0,
                               reinterpret_cast<const sockaddr*>(&kv.second), sizeof kv.second);
    if (n == static_cast<ssize_t>(p.size())) {
      ++sent_;
    } else {
      // UDP has no backpressure: a full socket buffer means the sample is dropped.
      ++send_errors_;
    }
  }
}

// ---------------------------------------------------------------- receiver

TelemetryReceiver::TelemetryReceiver(const std::string& bind_addr, std::uint16_t port, int rcvbuf)
    : fd_(udp_bind(bind_addr, port)) {
  // Bursts at high rates overflow the default receive buffer; ask for more.
  // (The kernel caps it at net.core.rmem_max.)
  set_buffer_sizes(fd_.get(), 0, rcvbuf);
}

std::size_t TelemetryReceiver::poll() {
  std::size_t count = 0;
  std::uint8_t buf[2048];
  for (;;) {
    const ssize_t n = ::recv(fd_.get(), buf, sizeof buf, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;  // EAGAIN or a transient ICMP-induced error
    }
    on_datagram(buf, static_cast<std::size_t>(n), mono_ns());
    ++count;
  }
  return count;
}

void TelemetryReceiver::on_datagram(const std::uint8_t* data, std::size_t n, std::uint64_t now_ns) {
  ++datagrams_;
  auto s = decode_telemetry(data, n);
  if (!s) {
    ++bad_;
    return;
  }
  using Verdict = StreamTracker::Verdict;
  const Verdict verdict = tracker_.on_packet(s->seq, s->t_send_ns, now_ns);
  if (verdict != Verdict::Duplicate && verdict != Verdict::OtherSession && now_ns >= s->t_send_ns) {
    latency_.add_ns(now_ns - s->t_send_ns);
  }
  if (StreamTracker::is_newest(verdict)) last_ = *s;
}

ReceiverStats TelemetryReceiver::stats() const {
  ReceiverStats r;
  r.seq = tracker_.stats();
  r.datagrams = datagrams_;
  r.bad_packets = bad_;
  r.one_way = latency_.summary();
  return r;
}

// ---------------------------------------------------------------- discovery

DiscoveryAnnouncer::DiscoveryAnnouncer(DiscoveryConfig cfg)
    : cfg_(std::move(cfg)), fd_(udp_bind("0.0.0.0", 0)) {
  const unsigned char ttl = static_cast<unsigned char>(cfg_.ttl);
  if (::setsockopt(fd_.get(), IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) < 0)
    throw_errno("IP_MULTICAST_TTL");
  const unsigned char loop = cfg_.loopback ? 1 : 0;
  if (::setsockopt(fd_.get(), IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) < 0)
    throw_errno("IP_MULTICAST_LOOP");
  if (cfg_.iface != "0.0.0.0") {
    const in_addr ifa = parse_addr(cfg_.iface);
    if (::setsockopt(fd_.get(), IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof ifa) < 0)
      throw_errno("IP_MULTICAST_IF");
  }
  dest_.sin_family = AF_INET;
  dest_.sin_port = htons(cfg_.port);
  dest_.sin_addr = parse_addr(cfg_.group);
}

bool DiscoveryAnnouncer::announce(const Announce& a) {
  const Packet p = encode_announce(a);
  const ssize_t n =
      ::sendto(fd_.get(), p.data(), p.size(), 0, reinterpret_cast<const sockaddr*>(&dest_), sizeof dest_);
  if (n != static_cast<ssize_t>(p.size())) return false;
  ++sent_;
  return true;
}

std::optional<Discovered> discover_server(const DiscoveryConfig& cfg, int timeout_ms) {
  // Bind to the group port with SO_REUSEADDR so several listeners on one host can coexist.
  // Binding to the group address (not INADDR_ANY) filters out unrelated unicast traffic.
  Fd fd = udp_bind(cfg.group, cfg.port, true);
  ip_mreq mreq{};
  mreq.imr_multiaddr = parse_addr(cfg.group);
  mreq.imr_interface = parse_addr(cfg.iface);
  if (::setsockopt(fd.get(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) < 0)
    throw_errno("IP_ADD_MEMBERSHIP");

  const std::uint64_t deadline = mono_ns() + static_cast<std::uint64_t>(timeout_ms) * std::uint64_t{1000000};
  std::uint8_t buf[2048];
  for (;;) {
    const std::uint64_t now = mono_ns();
    if (now >= deadline) return std::nullopt;
    pollfd p{fd.get(), POLLIN, 0};
    const int rc = ::poll(&p, 1, static_cast<int>((deadline - now) / 1'000'000ULL) + 1);
    if (rc < 0 && errno != EINTR) throw_errno("poll");
    if (rc <= 0) continue;
    sockaddr_in from{};
    socklen_t len = sizeof from;
    const ssize_t n = ::recvfrom(fd.get(), buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &len);
    if (n <= 0) continue;
    if (auto a = decode_announce(buf, static_cast<std::size_t>(n))) {
      return Discovered{*a, from};
    }
  }
}

}  // namespace rtn
