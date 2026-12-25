// telemetry_server: a simulated robot.
//  - TCP command server (epoll) on --port
//  - UDP telemetry at --rate Hz to every client that subscribed in its HELLO
//  - stops the robot when the client that drives it disconnects or times out
//  - optional multicast announcements for discovery (--announce)
//  - SIGINT/SIGTERM -> graceful shutdown (BYE, flush, drain)
#include <signal.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>

#include "args.hpp"
#include "rtn/byte_order.hpp"
#include "rtn/stats.hpp"
#include "rtn/tcp_server.hpp"
#include "rtn/udp.hpp"

using namespace rtn;
using namespace std::chrono;

namespace {

void usage() {
  std::puts(
      "telemetry_server [options]\n"
      "  --bind ADDR            TCP/UDP bind address (0.0.0.0)\n"
      "  --port N               TCP command port (47100)\n"
      "  --rate HZ              UDP telemetry rate per subscriber (100; 0 = off)\n"
      "  --id N --name S        robot id / name\n"
      "  --heartbeat-ms N       server heartbeat period (500)\n"
      "  --idle-timeout-ms N    drop clients silent for this long (2000)\n"
      "  --nodelay 0|1          TCP_NODELAY on accepted sockets (1)\n"
      "  --announce             multicast discovery announcements, 1 Hz\n"
      "  --mcast-group G --mcast-port N --mcast-iface ADDR\n"
      "  --duration S           exit (gracefully) after S seconds (0 = run until signal)\n"
      "  --stats-ms N           print stats every N ms (1000; 0 = off)\n"
      "  --json PATH            write a final stats summary");
}

struct Robot {
  float x = 0, y = 0, yaw = 0, vx = 0, wz = 0;
  bool estop = false;
  std::uint16_t battery_mv = 25200;
  void step(float dt) {
    yaw += wz * dt;
    x += vx * std::cos(yaw) * dt;
    y += vx * std::sin(yaw) * dt;
  }
};

}  // namespace

int main(int argc, char** argv) try {
  tools::Args a(argc, argv, {"announce"});
  if (a.help()) {
    usage();
    return 0;
  }
  ServerConfig cfg;
  cfg.bind_addr = a.str("bind", "0.0.0.0");
  cfg.port = static_cast<std::uint16_t>(a.num("port", 47100));
  cfg.server_id = static_cast<std::uint32_t>(a.num("id", 1));
  cfg.name = a.str("name", "robot-1");
  cfg.heartbeat_interval = milliseconds(a.num("heartbeat-ms", 500));
  cfg.idle_timeout = milliseconds(a.num("idle-timeout-ms", 2000));
  cfg.tcp_nodelay = a.num("nodelay", 1) != 0;
  const double rate = a.real("rate", 100.0);
  const bool announce = a.flag("announce");
  DiscoveryConfig dcfg;
  dcfg.group = a.str("mcast-group", dcfg.group);
  dcfg.port = static_cast<std::uint16_t>(a.num("mcast-port", dcfg.port));
  dcfg.iface = a.str("mcast-iface", dcfg.iface);
  const double run_seconds = a.real("duration", 0.0);
  const long stats_ms = static_cast<long>(a.num("stats-ms", 1000));
  const std::string json = a.str("json", "");
  a.check_unknown();

  // Block termination signals in every thread; the loop reads them from a signalfd.
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &mask, nullptr);
  Fd sfd(::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC));

  TcpServer server(cfg);
  TelemetryPublisher pub(cfg.bind_addr, 0);
  Robot robot;
  TcpServer::SessionId driver = 0;  // session whose SetVelocity is in effect (0 = none)
  std::unique_ptr<DiscoveryAnnouncer> announcer;
  if (announce) announcer = std::make_unique<DiscoveryAnnouncer>(dcfg);
  std::uint32_t announce_seq = 0;

  EventLoop& loop = server.loop();
  EventLoop::Token telemetry_timer = 0;
  // (Re)start the telemetry timer; also used by the SetTelemetryRate command.
  auto start_telemetry = [&](double hz) {
    if (telemetry_timer != 0) loop.remove(telemetry_timer);
    telemetry_timer = 0;
    if (hz <= 0) return;
    const auto period = duration_cast<nanoseconds>(duration<double>(1.0 / hz));
    const float dt = static_cast<float>(1.0 / hz);
    telemetry_timer = loop.add_timer(period, [&, dt] {
      robot.step(dt);
      if (pub.subscribers() == 0) return;
      TelemetrySample s;
      s.source_id = cfg.server_id;
      s.x = robot.x;
      s.y = robot.y;
      s.yaw = robot.yaw;
      s.vx = robot.vx;
      s.wz = robot.wz;
      s.battery_mv = robot.battery_mv;
      s.status = robot.estop ? 1 : 0;
      pub.publish(s);
    });
  };

  server.set_session_handler([&](const TcpServer::SessionInfo& s, bool up) {
    std::fprintf(stderr, "[server] client %u '%s' %s from %s\n", s.hello.client_id, s.hello.name.c_str(),
                 up ? "connected" : "disconnected", to_string(s.peer).c_str());
    if (!up && s.id == driver) {
      robot.vx = robot.wz = 0;
      driver = 0;
    }
    if (s.hello.udp_port == 0) return;
    if (up) {
      sockaddr_in dest = s.peer;
      dest.sin_port = htons(s.hello.udp_port);
      pub.add_subscriber(s.id, dest);
    } else {
      pub.remove_subscriber(s.id);
    }
  });
  server.set_command_handler([&](const TcpServer::SessionInfo& s, const Command& c) {
    ByteReader r(c.args.data(), c.args.size());
    switch (c.id) {
      case CommandId::SetVelocity: {
        float vx = 0, wz = 0;
        if (!r.f32(vx) || !r.f32(wz) || !std::isfinite(vx) || !std::isfinite(wz))
          return CommandStatus::BadArguments;
        if (!robot.estop) {
          robot.vx = vx;
          robot.wz = wz;
          driver = s.id;
        }
        return CommandStatus::Ok;
      }
      case CommandId::EStop:
        robot.estop = true;
        robot.vx = robot.wz = 0;
        return CommandStatus::Ok;
      case CommandId::SetTelemetryRate: {
        std::uint32_t hz = 0;
        if (!r.u32(hz) || hz > 10000) return CommandStatus::BadArguments;
        start_telemetry(hz);
        return CommandStatus::Ok;
      }
    }
    return CommandStatus::UnknownCommand;
  });

  start_telemetry(rate);
  loop.add(sfd.get(), EPOLLIN, [&](std::uint32_t) {
    signalfd_siginfo si{};
    while (::read(sfd.get(), &si, sizeof si) == sizeof si) {
      std::fprintf(stderr, "[server] signal %u: shutting down\n", si.ssi_signo);
      server.shutdown();
    }
  });
  if (announcer) {
    loop.add_timer(seconds(1), [&] {
      announcer->announce(Announce{cfg.server_id, announce_seq++, server.port(), 0, cfg.name});
    });
  }
  if (stats_ms > 0) {
    loop.add_timer(milliseconds(stats_ms), [&] {
      const auto st = server.stats();
      std::fprintf(
          stderr,
          "[server] clients=%llu frames_in=%llu frames_out=%llu udp_sent=%llu udp_err=%llu "
          "proto_err=%llu timeouts=%llu pauses=%llu\n",
          static_cast<unsigned long long>(st.active), static_cast<unsigned long long>(st.frames_in),
          static_cast<unsigned long long>(st.frames_out), static_cast<unsigned long long>(pub.sent()),
          static_cast<unsigned long long>(pub.send_errors()),
          static_cast<unsigned long long>(st.protocol_errors), static_cast<unsigned long long>(st.timeouts),
          static_cast<unsigned long long>(st.read_pauses));
    });
  }
  if (run_seconds > 0) {
    const std::uint64_t end = mono_ns() + static_cast<std::uint64_t>(run_seconds * 1e9);
    loop.add_timer(milliseconds(50), [&, end] {
      if (mono_ns() >= end) server.shutdown();
    });
  }

  std::fprintf(stderr, "[server] '%s' listening on %s:%u, telemetry %.0f Hz%s\n", cfg.name.c_str(),
               cfg.bind_addr.c_str(), server.port(), rate, announce ? ", announcing" : "");
  server.run();

  const auto st = server.stats();
  if (!json.empty()) {
    std::ofstream o(json);
    o << "{\"accepted\":" << st.accepted << ",\"closed\":" << st.closed << ",\"frames_in\":" << st.frames_in
      << ",\"frames_out\":" << st.frames_out << ",\"bytes_in\":" << st.bytes_in
      << ",\"bytes_out\":" << st.bytes_out << ",\"commands\":" << st.commands << ",\"echoes\":" << st.echoes
      << ",\"protocol_errors\":" << st.protocol_errors << ",\"timeouts\":" << st.timeouts
      << ",\"read_pauses\":" << st.read_pauses << ",\"overload_drops\":" << st.overload_drops
      << ",\"udp_sent\":" << pub.sent() << ",\"udp_send_errors\":" << pub.send_errors() << "}\n";
  }
  std::fprintf(stderr, "[server] stopped: accepted=%llu udp_sent=%llu\n",
               static_cast<unsigned long long>(st.accepted), static_cast<unsigned long long>(pub.sent()));
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "telemetry_server: %s\n", e.what());
  return 1;
}
