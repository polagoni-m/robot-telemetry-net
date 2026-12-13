#include <gtest/gtest.h>
#include <sys/socket.h>

#include <atomic>
#include <memory>
#include <thread>

#include "test_util.hpp"

using namespace rtn;
using namespace rtn::test;
using namespace std::chrono_literals;

namespace {

// A port that nothing listens on (bind ephemeral, then close it).
std::uint16_t free_port() {
  Fd fd = tcp_listen("127.0.0.1", 0);
  return local_port(fd.get());
}

}  // namespace

TEST(Reconnect, ClientReconnectsAfterServerRestart) {
  auto server = std::make_unique<TcpServer>(fast_server_config());
  const std::uint16_t port = server->port();
  server->start();

  TcpClient client(fast_client_config(port));
  std::atomic<int> echoes{0};
  client.set_frame_handler([&](const Frame& f) {
    if (f.type == MsgType::EchoReply) ++echoes;
  });
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  ASSERT_TRUE(client.send(MsgType::EchoRequest, {1}));
  ASSERT_TRUE(eventually([&] { return echoes.load() == 1; }));

  // Stop the server (graceful: client gets BYE) and keep it down for a while.
  server->shutdown();
  server->join();
  server.reset();
  EXPECT_TRUE(eventually([&] { return client.stats().byes_received == 1; }));
  std::this_thread::sleep_for(300ms);
  EXPECT_NE(client.state(), ClientState::Connected);
  EXPECT_FALSE(client.send(MsgType::EchoRequest, {2}).has_value());  // refused while down
  const auto down = client.stats();
  EXPECT_GE(down.connect_failures, 1U);

  // Restart on the same port (SO_REUSEADDR lets us rebind despite TIME_WAIT).
  auto cfg = fast_server_config();
  cfg.port = port;
  server = std::make_unique<TcpServer>(cfg);
  server->start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  ASSERT_TRUE(client.send(MsgType::EchoRequest, {3}));
  EXPECT_TRUE(eventually([&] { return echoes.load() == 2; }));
  EXPECT_EQ(client.stats().connects, 2U);
  client.stop();
  server->shutdown();
  server->join();
}

TEST(Reconnect, BacksOffInsteadOfSpinning) {
  auto cfg = fast_client_config(free_port());
  cfg.backoff.initial = 20ms;
  cfg.backoff.max = 160ms;
  cfg.backoff.jitter = 0.0;
  TcpClient client(cfg);
  client.start();
  std::this_thread::sleep_for(1000ms);
  const auto st = client.stats();
  client.stop();
  // Schedule 20,40,80,160,160,... ms: about 8 attempts fit in one second.
  // A client without backoff would make thousands.
  EXPECT_GE(st.connect_attempts, 4U);
  EXPECT_LE(st.connect_attempts, 12U);
  EXPECT_EQ(st.connects, 0U);
  EXPECT_EQ(st.last_backoff_ms, 160);
}

TEST(Reconnect, HeartbeatTimeoutDetectsDeadServer) {
  MuteServer mute;
  auto cfg = fast_client_config(mute.port());
  cfg.idle_timeout = 300ms;
  TcpClient client(cfg);
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  // The server never answers heartbeats: the client must notice and reconnect.
  EXPECT_TRUE(eventually([&] { return client.stats().timeouts >= 1; }, 3000));
  EXPECT_TRUE(eventually([&] { return mute.accepted() >= 2; }, 3000));
  client.stop();
}

TEST(Reconnect, ManyClientsSurviveRestart) {
  auto server = std::make_unique<TcpServer>(fast_server_config());
  const std::uint16_t port = server->port();
  server->start();
  std::vector<std::unique_ptr<TcpClient>> clients;
  for (int i = 0; i < 20; ++i) {
    auto cfg = fast_client_config(port);
    cfg.backoff.seed = static_cast<std::uint64_t>(i) + 1;  // decorrelated jitter per client
    clients.push_back(std::make_unique<TcpClient>(cfg));
    clients.back()->start();
  }
  for (auto& c : clients) ASSERT_TRUE(c->wait_for_state(ClientState::Connected, 5000ms));
  server->shutdown();
  server->join();
  server.reset();
  std::this_thread::sleep_for(200ms);
  auto cfg = fast_server_config();
  cfg.port = port;
  server = std::make_unique<TcpServer>(cfg);
  server->start();
  for (auto& c : clients) EXPECT_TRUE(c->wait_for_state(ClientState::Connected, 5000ms));
  EXPECT_TRUE(eventually([&] { return server->active_sessions() == clients.size(); }));
  for (auto& c : clients) c->stop();
  server->shutdown();
  server->join();
}
