#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <vector>

#include "test_util.hpp"

using namespace rtn;
using namespace rtn::test;
using namespace std::chrono_literals;

TEST(TcpServer, HandshakeEchoCommandHeartbeat) {
  TcpServer server(fast_server_config());
  std::atomic<int> commands{0};
  server.set_command_handler([&](const TcpServer::SessionInfo& who, const Command& c) {
    EXPECT_EQ(who.hello.client_id, 9U);
    ++commands;
    return c.id == CommandId::SetVelocity ? CommandStatus::Ok : CommandStatus::UnknownCommand;
  });
  server.start();

  RawClient c(server.port());
  c.hello(9);
  auto ack = c.read_until(MsgType::HelloAck);
  ASSERT_TRUE(ack);
  HelloAck info;
  ASSERT_TRUE(info.decode(ack->payload));
  EXPECT_EQ(info.heartbeat_interval_ms, 100U);

  const std::vector<std::uint8_t> blob = {1, 2, 3, 4, 5};
  c.send_frame(MsgType::EchoRequest, blob);
  auto echo = c.read_until(MsgType::EchoReply);
  ASSERT_TRUE(echo);
  EXPECT_EQ(echo->payload, blob);

  const std::uint32_t seq = c.send_frame(MsgType::Command, Command::set_velocity(1.0F, 0.0F).encode());
  auto cack = c.read_until(MsgType::CommandAck);
  ASSERT_TRUE(cack);
  CommandAck a;
  ASSERT_TRUE(a.decode(cack->payload));
  EXPECT_EQ(a.acked_seq, seq);
  EXPECT_EQ(a.status, CommandStatus::Ok);

  c.send_frame(MsgType::Command, Command{CommandId::EStop, {}}.encode());
  cack = c.read_until(MsgType::CommandAck);
  ASSERT_TRUE(cack);
  ASSERT_TRUE(a.decode(cack->payload));
  EXPECT_EQ(a.status, CommandStatus::UnknownCommand);

  c.send_frame(MsgType::Heartbeat, {0, 0, 0, 0, 0, 0, 0, 42});
  auto hb = c.read_until(MsgType::HeartbeatAck);
  ASSERT_TRUE(hb);
  EXPECT_EQ(hb->payload.back(), 42);

  // The server also heartbeats an idle client on its own.
  EXPECT_TRUE(c.read_until(MsgType::Heartbeat, 1000).has_value());
  EXPECT_EQ(commands.load(), 2);
  server.shutdown();
  server.join();
}

TEST(TcpServer, ManyClientsConcurrently) {
  constexpr int kClients = 64;
  constexpr int kEchoesEach = 50;
  TcpServer server(fast_server_config());
  server.start();

  std::atomic<int> replies{0};
  std::vector<std::unique_ptr<TcpClient>> clients;
  for (int i = 0; i < kClients; ++i) {
    auto cfg = fast_client_config(server.port());
    cfg.client_id = static_cast<std::uint32_t>(i + 1);
    auto c = std::make_unique<TcpClient>(cfg);
    c->set_frame_handler([&](const Frame& f) {
      if (f.type == MsgType::EchoReply) ++replies;
    });
    c->start();
    clients.push_back(std::move(c));
  }
  for (auto& c : clients) ASSERT_TRUE(c->wait_for_state(ClientState::Connected, 5000ms));
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == kClients; }));

  for (int k = 0; k < kEchoesEach; ++k) {
    for (auto& c : clients) ASSERT_TRUE(c->send(MsgType::EchoRequest, std::vector<std::uint8_t>(64, 7)));
  }
  EXPECT_TRUE(eventually([&] { return replies.load() == kClients * kEchoesEach; }, 10000)) << replies.load();
  for (auto& c : clients) c->stop();
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  const auto st = server.stats();
  EXPECT_EQ(st.accepted, static_cast<std::uint64_t>(kClients));
  EXPECT_EQ(st.echoes, static_cast<std::uint64_t>(kClients * kEchoesEach));
  EXPECT_EQ(st.protocol_errors, 0U);
  EXPECT_EQ(st.timeouts, 0U);
  server.shutdown();
  server.join();
}

TEST(TcpServer, SilentClientIsTimedOut) {
  TcpServer server(fast_server_config());
  server.start();
  RawClient c(server.port());
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  // Never answer anything; the server must give up after idle_timeout (600 ms).
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_TRUE(c.wait_closed(3000));
  const auto dt = std::chrono::steady_clock::now() - t0;
  EXPECT_GE(dt, 400ms);
  EXPECT_TRUE(eventually([&] { return server.stats().timeouts == 1; }));
  server.shutdown();
  server.join();
}

TEST(TcpServer, FirstFrameMustBeHello) {
  TcpServer server(fast_server_config());
  server.start();
  RawClient c(server.port());
  c.send_frame(MsgType::Command, Command{CommandId::EStop, {}}.encode());
  auto err = c.read_until(MsgType::Error);
  ASSERT_TRUE(err);
  ErrorMsg e;
  ASSERT_TRUE(e.decode(err->payload));
  EXPECT_EQ(e.code, ErrorCode::BadHandshake);
  EXPECT_TRUE(c.wait_closed());
  EXPECT_EQ(server.stats().handshake_failures, 1U);
  server.shutdown();
  server.join();
}

TEST(TcpServer, SequenceGapIsRejected) {
  TcpServer server(fast_server_config());
  server.start();
  RawClient c(server.port());
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  c.send_bytes(encode_frame(MsgType::Heartbeat, 5, {}));  // expected seq 1
  auto err = c.read_until(MsgType::Error);
  ASSERT_TRUE(err);
  ErrorMsg e;
  ASSERT_TRUE(e.decode(err->payload));
  EXPECT_EQ(e.code, ErrorCode::SequenceError);
  EXPECT_TRUE(c.wait_closed());
  server.shutdown();
  server.join();
}

TEST(TcpServer, LargeEchoSurvivesPartialWrites) {
  auto cfg = fast_server_config();
  cfg.idle_timeout = 5000ms;  // the raw client sends no heartbeats while it reads
  cfg.sndbuf = 64 * 1024;     // a 900 KiB reply cannot fit in one write
  TcpServer server(cfg);
  server.start();
  RawClient c(server.port());
  set_buffer_sizes(c.fd(), 0, 64 * 1024);  // small receive window on our side
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  std::vector<std::uint8_t> big(900 * 1024);
  for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 2654435761U >> 24);
  std::thread sender([&] { c.send_frame(MsgType::EchoRequest, big); });
  std::this_thread::sleep_for(200ms);  // let the server's reply back up against our tiny window
  auto echo = c.read_until(MsgType::EchoReply, 5000);
  sender.join();
  {
    const auto st = server.stats();
    ASSERT_TRUE(echo) << "timeouts=" << st.timeouts << " forced=" << st.forced_closes
                      << " perr=" << st.protocol_errors << " bytes_in=" << st.bytes_in
                      << " bytes_out=" << st.bytes_out << " echoes=" << st.echoes;
  }
  EXPECT_EQ(echo->payload, big);
  EXPECT_GT(server.stats().partial_writes, 0U);
  server.shutdown();
  server.join();
}

TEST(TcpServer, GracefulShutdownSendsByeAndExits) {
  TcpServer server(fast_server_config());
  server.start();
  auto cfg = fast_client_config(server.port());
  cfg.auto_reconnect = false;
  TcpClient client(cfg);
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  RawClient raw(server.port());
  raw.hello(2);
  ASSERT_TRUE(raw.read_until(MsgType::HelloAck));

  const auto t0 = std::chrono::steady_clock::now();
  server.shutdown();
  server.join();
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);
  EXPECT_TRUE(raw.read_until(MsgType::Bye, 1000).has_value());
  EXPECT_TRUE(eventually([&] { return client.stats().byes_received == 1; }));
  EXPECT_TRUE(client.wait_for_state(ClientState::Idle, 2000ms));
  client.stop();
}

TEST(TcpServer, ClientByeClosesCleanly) {
  TcpServer server(fast_server_config());
  server.start();
  TcpClient client(fast_client_config(server.port()));
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  ASSERT_TRUE(eventually([&] { return server.active_sessions() == 1; }));
  client.stop();
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  const auto st = server.stats();
  EXPECT_EQ(st.closed, 1U);
  EXPECT_EQ(st.forced_closes, 0U);  // closed through the lingering-close path, not a deadline
  server.shutdown();
  server.join();
}

TEST(TcpClientStop, CommandsStillInTheKernelReachASlowServer) {
  // The server has not read the last commands when the client stops, and an
  // ack arrives after the client's BYE. The client must keep its socket open
  // until the server closes: a closed socket would answer the ack with an RST,
  // and the unsent commands would be dropped.
  Fd listener = tcp_listen("127.0.0.1", 0);
  set_buffer_sizes(listener.get(), 0, 2048);  // inherited: most commands wait in the client's kernel
  TcpClient client(fast_client_config(local_port(listener.get())));
  client.start();
  pollfd lp{listener.get(), POLLIN, 0};
  ASSERT_EQ(::poll(&lp, 1, 3000), 1);
  Fd conn(::accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC));
  ASSERT_TRUE(conn.valid());
  const auto send_all = [&](const std::vector<std::uint8_t>& b) {
    return ::send(conn.get(), b.data(), b.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(b.size());
  };
  ASSERT_TRUE(send_all(encode_frame(MsgType::HelloAck, 0, HelloAck{1, 100, 600, "raw"}.encode())));
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));

  constexpr int kCommands = 30;
  const Command cmd{CommandId::SetVelocity, std::vector<std::uint8_t>(400, 0)};
  for (int i = 0; i < kCommands; ++i) ASSERT_TRUE(client.send_command(cmd));
  std::thread stopper([&] { client.stop(); });
  EXPECT_TRUE(eventually(
      [&] { return client.state() == ClientState::Closing || client.state() == ClientState::Stopped; }));
  std::this_thread::sleep_for(50ms);  // time for the client to flush
  EXPECT_TRUE(send_all(encode_frame(MsgType::CommandAck, 1, CommandAck{1, CommandStatus::Ok}.encode())));
  std::this_thread::sleep_for(20ms);

  int commands = 0;
  bool bye = false;
  FrameDecoder dec;
  std::uint8_t buf[4096];
  for (;;) {
    const ssize_t n = ::recv(conn.get(), buf, sizeof buf, 0);
    if (n <= 0) break;  // FIN, or ECONNRESET
    dec.feed(buf, static_cast<std::size_t>(n));
    Frame f;
    while (dec.next(f) == DecodeStatus::Frame) {
      if (f.type == MsgType::Command) ++commands;
      if (f.type == MsgType::Bye) bye = true;
    }
  }
  conn.reset();
  stopper.join();
  EXPECT_EQ(commands, kCommands);
  EXPECT_TRUE(bye);
  EXPECT_EQ(client.stats().disconnects, 0U);  // a requested stop is not a lost connection
}

TEST(TcpClientStop, EveryCommandSentBeforeStopIsExecuted) {
  TcpServer server(fast_server_config());
  std::atomic<int> executed{0};
  server.set_command_handler([&](const TcpServer::SessionInfo&, const Command&) {
    ++executed;
    return CommandStatus::Ok;
  });
  server.start();
  constexpr int kRounds = 100;
  constexpr int kCommands = 20;
  for (int r = 1; r <= kRounds; ++r) {
    TcpClient client(fast_client_config(server.port()));
    client.start();
    ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
    for (int i = 0; i < kCommands; ++i) ASSERT_TRUE(client.send_command(Command::set_velocity(0.0F, 0.0F)));
    client.stop();
    ASSERT_TRUE(eventually([&] { return executed == r * kCommands; }, 1000))
        << "round " << r << ": " << executed - (r - 1) * kCommands << " of " << kCommands;
  }
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  EXPECT_EQ(server.stats().forced_closes, 0U);
  server.shutdown();
  server.join();
}
