// UDP telemetry stream and multicast discovery.
//
// Telemetry is fire-and-forget: a late sample is worth less than the next
// one, so there is no retransmission. The receiver measures what the network
// did to the stream (loss, reordering, duplication, one-way delay) instead.
#pragma once

#include <netinet/in.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "rtn/seq.hpp"
#include "rtn/socket.hpp"
#include "rtn/stats.hpp"
#include "rtn/telemetry.hpp"

namespace rtn {

/// Sends each telemetry sample to every subscribed endpoint.
class TelemetryPublisher {
 public:
  explicit TelemetryPublisher(const std::string& bind_addr = "0.0.0.0", std::uint16_t port = 0);

  void add_subscriber(std::uint64_t key, const sockaddr_in& dest);
  void remove_subscriber(std::uint64_t key);
  std::size_t subscribers() const { return subs_.size(); }

  /// Stamps seq and t_send_ns, then sends one datagram per subscriber.
  void publish(TelemetrySample sample);

  std::uint64_t sent() const { return sent_; }
  std::uint64_t send_errors() const { return send_errors_; }  // EAGAIN/ENOBUFS etc.
  std::uint32_t next_seq() const { return seq_; }
  int fd() const { return fd_.get(); }

 private:
  Fd fd_;
  std::map<std::uint64_t, sockaddr_in> subs_;
  std::uint32_t seq_ = 0;
  std::uint64_t sent_ = 0;
  std::uint64_t send_errors_ = 0;
};

struct ReceiverStats {
  SeqStats seq;
  std::uint64_t datagrams = 0;
  std::uint64_t bad_packets = 0;  // wrong size, magic, version or CRC
  LatencySummary one_way;         // valid only when sender and receiver share a clock
};

/// Receives one telemetry stream, validates it and keeps loss/reorder/dup and
/// delay stats. Follows a restarted sender (see StreamTracker).
class TelemetryReceiver {
 public:
  explicit TelemetryReceiver(const std::string& bind_addr = "0.0.0.0", std::uint16_t port = 0,
                             int rcvbuf = 4 << 20);

  /// Drain the socket (non-blocking). Returns datagrams read.
  std::size_t poll();
  /// Feed one datagram directly (used by tests and by poll()).
  void on_datagram(const std::uint8_t* data, std::size_t n, std::uint64_t now_ns);

  ReceiverStats stats() const;
  /// Newest sample of the current session; late packets never replace it.
  std::optional<TelemetrySample> last() const { return last_; }
  std::uint16_t port() const { return local_port(fd_.get()); }
  int fd() const { return fd_.get(); }

 private:
  Fd fd_;
  StreamTracker tracker_;
  LatencyRecorder latency_;
  std::uint64_t datagrams_ = 0;
  std::uint64_t bad_ = 0;
  std::optional<TelemetrySample> last_;
};

struct DiscoveryConfig {
  std::string group = "239.255.77.77";  // administratively scoped (RFC 2365)
  std::uint16_t port = 47700;
  std::string iface = "0.0.0.0";  // IPv4 address of the interface to use (0.0.0.0 = default route)
  int ttl = 1;                    // stay on the local link
  bool loopback = true;           // deliver to listeners on this host too
};

/// Periodically multicasts an Announce so clients can find the server.
class DiscoveryAnnouncer {
 public:
  explicit DiscoveryAnnouncer(DiscoveryConfig cfg);
  bool announce(const Announce& a);  // false on send error
  std::uint64_t sent() const { return sent_; }

 private:
  DiscoveryConfig cfg_;
  Fd fd_;
  sockaddr_in dest_{};
  std::uint64_t sent_ = 0;
};

struct Discovered {
  Announce announce;
  sockaddr_in from{};  // the server's address as seen on the wire
};

/// Join the group and wait up to timeout_ms for the first valid Announce.
std::optional<Discovered> discover_server(const DiscoveryConfig& cfg, int timeout_ms);

}  // namespace rtn
