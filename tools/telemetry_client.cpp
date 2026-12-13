// telemetry_client: an operator console.
//  - finds the robot by --host/--port or by multicast discovery (--discover)
//  - TCP: HELLO (with its UDP port), periodic SetVelocity commands, measures
//    command round-trip time from send to COMMAND_ACK; reconnects on failure
//  - UDP: receives telemetry and reports loss / reorder / duplicates / one-way delay
#include <arpa/inet.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <unordered_map>

#include "args.hpp"
#include "rtn/stats.hpp"
#include "rtn/tcp_client.hpp"
#include "rtn/udp.hpp"

using namespace rtn;
using namespace std::chrono;

namespace {

void usage() {
  std::puts(
      "telemetry_client [options]\n"
      "  --host ADDR --port N    server address (127.0.0.1:47100)\n"
      "  --discover              find the server by multicast instead of --host/--port\n"
      "  --mcast-group G --mcast-port N --mcast-iface ADDR --discover-timeout-ms N\n"
      "  --udp-bind ADDR         local address for telemetry (0.0.0.0)\n"
      "  --udp-port N            local UDP port (0 = ephemeral)\n"
      "  --id N --name S         client id / name\n"
      "  --cmd-rate HZ           SetVelocity commands per second (10; 0 = none)\n"
      "  --heartbeat-ms N --idle-timeout-ms N\n"
      "  --duration S            run time in seconds (10; 0 = until signal)\n"
      "  --stats-ms N            print stats every N ms (1000; 0 = off)\n"
      "  --json PATH             write final stats as JSON");
}

std::string seq_json(const SeqStats& s) {
  char buf[400];
  std::snprintf(buf, sizeof buf,
                "{\"received\":%llu,\"unique\":%llu,\"expected\":%llu,\"lost\":%llu,\"loss_pct\":%.4f,"
                "\"reordered\":%llu,\"duplicates\":%llu,\"too_old\":%llu,\"max_reorder_distance\":%llu}",
                static_cast<unsigned long long>(s.received), static_cast<unsigned long long>(s.unique),
                static_cast<unsigned long long>(s.expected), static_cast<unsigned long long>(s.lost),
                100.0 * s.loss_ratio(), static_cast<unsigned long long>(s.reordered),
                static_cast<unsigned long long>(s.duplicates), static_cast<unsigned long long>(s.too_old),
                static_cast<unsigned long long>(s.max_reorder_distance));
  return buf;
}

}  // namespace

int main(int argc, char** argv) try {
  tools::Args a(argc, argv, {"discover"});
  if (a.help()) {
    usage();
    return 0;
  }
  ClientConfig cfg;
  cfg.host = a.str("host", "127.0.0.1");
  cfg.port = static_cast<std::uint16_t>(a.num("port", 47100));
  cfg.client_id = static_cast<std::uint32_t>(a.num("id", 1));
  cfg.name = a.str("name", "operator");
  cfg.heartbeat_interval = milliseconds(a.num("heartbeat-ms", 500));
  cfg.idle_timeout = milliseconds(a.num("idle-timeout-ms", 2000));
  cfg.backoff.seed = cfg.client_id;
  const bool discover = a.flag("discover");
  DiscoveryConfig dcfg;
  dcfg.group = a.str("mcast-group", dcfg.group);
  dcfg.port = static_cast<std::uint16_t>(a.num("mcast-port", dcfg.port));
  dcfg.iface = a.str("mcast-iface", dcfg.iface);
  const int discover_timeout = static_cast<int>(a.num("discover-timeout-ms", 5000));
  const std::string udp_bind_addr = a.str("udp-bind", "0.0.0.0");
  const auto udp_port = static_cast<std::uint16_t>(a.num("udp-port", 0));
  const double cmd_rate = a.real("cmd-rate", 10.0);
  const double run_seconds = a.real("duration", 10.0);
  const long stats_ms = static_cast<long>(a.num("stats-ms", 1000));
  const std::string json = a.str("json", "");
  a.check_unknown();

  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &mask, nullptr);  // before any thread starts
  Fd sfd(::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC));

  if (discover) {
    std::fprintf(stderr, "[client] discovering on %s:%u ...\n", dcfg.group.c_str(), dcfg.port);
    auto d = discover_server(dcfg, discover_timeout);
    if (!d) {
      std::fprintf(stderr, "[client] no server announced itself within %d ms\n", discover_timeout);
      return 2;
    }
    char ip[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &d->from.sin_addr, ip, sizeof ip);
    cfg.host = ip;  // the announcement's source address is the server's address
    cfg.port = d->announce.tcp_port;
    std::fprintf(stderr, "[client] found '%s' (id %u) at %s:%u\n", d->announce.name.c_str(),
                 d->announce.source_id, cfg.host.c_str(), cfg.port);
  }

  TelemetryReceiver rx(udp_bind_addr, udp_port);
  cfg.udp_port = rx.port();

  std::mutex mu;
  std::unordered_map<std::uint32_t, std::uint64_t> in_flight;  // command seq -> send time
  LatencyRecorder cmd_rtt;
  std::uint64_t acks = 0, sent = 0, refused = 0;

  TcpClient client(cfg);
  client.set_frame_handler([&](const Frame& f) {
    if (f.type != MsgType::CommandAck) return;
    CommandAck ack;
    if (!ack.decode(f.payload)) return;
    const std::uint64_t now = mono_ns();
    std::lock_guard<std::mutex> lk(mu);
    auto it = in_flight.find(ack.acked_seq);
    if (it == in_flight.end()) return;
    cmd_rtt.add_ns(now - it->second);
    in_flight.erase(it);
    ++acks;
  });
  client.set_state_handler([](ClientState s) { std::fprintf(stderr, "[client] state: %s\n", to_string(s)); });
  client.start();

  EventLoop loop;
  loop.add(rx.fd(), EPOLLIN, [&](std::uint32_t) { rx.poll(); });
  loop.add(sfd.get(), EPOLLIN, [&](std::uint32_t) {
    signalfd_siginfo si{};
    while (::read(sfd.get(), &si, sizeof si) == sizeof si) loop.stop();
  });
  if (cmd_rate > 0) {
    float t = 0;
    loop.add_timer(duration_cast<nanoseconds>(duration<double>(1.0 / cmd_rate)), [&, t]() mutable {
      t += static_cast<float>(1.0 / cmd_rate);
      if (client.state() != ClientState::Connected) return;
      // Hold the lock across send so the ack handler cannot see the ack first.
      std::lock_guard<std::mutex> lk(mu);
      const std::uint64_t now = mono_ns();
      auto seq = client.send_command(Command::set_velocity(0.5F, 0.2F * std::sin(t)));
      if (seq) {
        in_flight[*seq] = now;
        ++sent;
      } else {
        ++refused;
      }
      // Commands lost to a reconnect never get an ack; forget them after 5 s.
      for (auto it = in_flight.begin(); it != in_flight.end();) {
        it = (now - it->second > 5'000'000'000ULL) ? in_flight.erase(it) : std::next(it);
      }
    });
  }
  if (stats_ms > 0) {
    loop.add_timer(milliseconds(stats_ms), [&] {
      const auto st = rx.stats();
      std::lock_guard<std::mutex> lk(mu);
      std::fprintf(stderr,
                   "[client] udp rx=%llu lost=%llu reord=%llu dup=%llu | cmds sent=%llu acked=%llu | %s\n",
                   static_cast<unsigned long long>(st.seq.received),
                   static_cast<unsigned long long>(st.seq.lost),
                   static_cast<unsigned long long>(st.seq.reordered),
                   static_cast<unsigned long long>(st.seq.duplicates), static_cast<unsigned long long>(sent),
                   static_cast<unsigned long long>(acks), to_string(client.state()));
    });
  }
  if (run_seconds > 0) {
    const std::uint64_t end = mono_ns() + static_cast<std::uint64_t>(run_seconds * 1e9);
    loop.add_timer(milliseconds(20), [&, end] {
      if (mono_ns() >= end) loop.stop();
    });
  }
  loop.run();
  client.stop();
  rx.poll();

  const auto st = rx.stats();
  const auto cs = client.stats();
  LatencySummary rtt;
  {
    std::lock_guard<std::mutex> lk(mu);
    rtt = cmd_rtt.summary();
  }
  std::string out = "{\"udp\":" + seq_json(st.seq) + ",\"udp_bad_packets\":" + std::to_string(st.bad_packets) +
                    ",\"udp_one_way\":" + to_json(st.one_way) + ",\"commands\":{\"sent\":" +
                    std::to_string(sent) + ",\"acked\":" + std::to_string(acks) +
                    ",\"refused\":" + std::to_string(refused) + ",\"rtt\":" + to_json(rtt) +
                    "},\"tcp\":{\"connects\":" + std::to_string(cs.connects) +
                    ",\"disconnects\":" + std::to_string(cs.disconnects) +
                    ",\"timeouts\":" + std::to_string(cs.timeouts) +
                    ",\"connect_failures\":" + std::to_string(cs.connect_failures) + "}}";
  std::printf("%s\n", out.c_str());
  if (!json.empty()) std::ofstream(json) << out << "\n";
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "telemetry_client: %s\n", e.what());
  return 1;
}
