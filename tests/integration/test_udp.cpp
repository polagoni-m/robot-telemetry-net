#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "rtn/udp.hpp"
#include "test_util.hpp"

using namespace rtn;
using namespace rtn::test;
using namespace std::chrono_literals;

TEST(Udp, LoopbackStreamHasNoLossOrReorder) {
  TelemetryReceiver rx("127.0.0.1", 0);
  TelemetryPublisher tx("127.0.0.1", 0);
  tx.add_subscriber(1, resolve_ipv4("127.0.0.1", rx.port()));
  for (int i = 0; i < 2000; ++i) {
    tx.publish(TelemetrySample{});
    if (i % 100 == 0) rx.poll();
  }
  EXPECT_TRUE(eventually([&] {
    rx.poll();
    return rx.stats().seq.received == 2000;
  }));
  const auto st = rx.stats();
  EXPECT_EQ(st.seq.lost, 0U);
  EXPECT_EQ(st.seq.reordered, 0U);
  EXPECT_EQ(st.seq.duplicates, 0U);
  EXPECT_EQ(st.bad_packets, 0U);
  EXPECT_EQ(st.one_way.count, 2000U);
  EXPECT_EQ(tx.send_errors(), 0U);
}

TEST(Udp, ServerStreamsToSubscribedClient) {
  // Full path: client says HELLO with its UDP port, the server subscribes the
  // client's address, a timer publishes telemetry, the client receives it.
  TelemetryReceiver rx("127.0.0.1", 0);
  TcpServer server(fast_server_config());
  TelemetryPublisher pub("127.0.0.1", 0);
  server.set_session_handler([&](const TcpServer::SessionInfo& s, bool up) {
    if (s.hello.udp_port == 0) return;
    if (up) {
      sockaddr_in dest = s.peer;
      dest.sin_port = htons(s.hello.udp_port);
      pub.add_subscriber(s.id, dest);
    } else {
      pub.remove_subscriber(s.id);
    }
  });
  server.loop().add_timer(2ms, [&] {
    if (pub.subscribers() > 0) pub.publish(TelemetrySample{});
  });
  server.start();

  auto cfg = fast_client_config(server.port());
  cfg.udp_port = rx.port();
  TcpClient client(cfg);
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  EXPECT_TRUE(eventually([&] {
    rx.poll();
    return rx.stats().seq.received >= 100;
  }));
  client.stop();
  server.shutdown();
  server.join();
  rx.poll();
  const auto st = rx.stats();
  EXPECT_EQ(st.seq.duplicates, 0U);
  EXPECT_EQ(st.bad_packets, 0U);
}

TEST(Udp, MulticastDiscovery) {
  DiscoveryConfig cfg;
  cfg.port = 47791;  // test-only port
  cfg.iface = "127.0.0.1";
  std::atomic<bool> stop{false};
  std::thread announcer([&] {
    DiscoveryAnnouncer a(cfg);
    std::uint32_t seq = 0;
    while (!stop) {
      a.announce(Announce{42, seq++, 47100, 47101, "robot-test"});
      std::this_thread::sleep_for(20ms);
    }
  });
  std::optional<Discovered> d;
  try {
    d = discover_server(cfg, 2000);
  } catch (const std::exception& e) {
    stop = true;
    announcer.join();
    GTEST_SKIP() << "multicast not usable on this host: " << e.what();
  }
  stop = true;
  announcer.join();
  if (!d) GTEST_SKIP() << "no multicast delivery on loopback here (no multicast route)";
  EXPECT_EQ(d->announce.source_id, 42U);
  EXPECT_EQ(d->announce.tcp_port, 47100);
  EXPECT_EQ(d->announce.name, "robot-test");
  EXPECT_EQ(to_string(d->from).rfind("127.0.0.1:", 0), 0U);
}
