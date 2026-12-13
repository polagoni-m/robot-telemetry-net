#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "test_util.hpp"

using namespace rtn;
using namespace rtn::test;
using namespace std::chrono_literals;

TEST(Backpressure, ServerStopsReadingFromClientThatDoesNotRead) {
  auto cfg = fast_server_config();
  cfg.idle_timeout = 5000ms;  // the slow client is slow on purpose
  cfg.limits.send_high_watermark = 256 * 1024;
  cfg.limits.send_low_watermark = 64 * 1024;
  cfg.limits.send_hard_limit = 4 * 1024 * 1024;
  TcpServer server(cfg);
  server.start();

  RawClient slow(server.port());
  slow.hello();
  ASSERT_TRUE(slow.read_until(MsgType::HelloAck));

  constexpr int kRequests = 600;
  const std::vector<std::uint8_t> payload(16 * 1024, 0xAB);  // ~9.6 MB of echo requests in total
  std::atomic<bool> sent_all{false};
  std::thread writer([&] {
    for (int i = 0; i < kRequests; ++i) slow.send_frame(MsgType::EchoRequest, payload);
    sent_all = true;
  });

  // Without reading, the server's queue for us hits the high watermark and it
  // must pause reading; then kernel buffers fill and our writer blocks.
  ASSERT_TRUE(eventually([&] { return server.stats().read_pauses >= 1; }, 5000));
  std::this_thread::sleep_for(200ms);
  EXPECT_FALSE(sent_all.load()) << "TCP flow control should be holding the writer back";

  // Meanwhile other clients are served normally: one slow peer does not block the loop.
  RawClient other(server.port());
  other.hello(2);
  ASSERT_TRUE(other.read_until(MsgType::HelloAck, 1000));
  other.send_frame(MsgType::EchoRequest, {1});
  ASSERT_TRUE(other.read_until(MsgType::EchoReply, 1000));

  // Now drain: every request must be answered exactly once, nothing dropped.
  int got = 0;
  while (got < kRequests) {
    auto f = slow.read_frame(5000);
    ASSERT_TRUE(f.has_value()) << "after " << got << " replies";
    if (f->type == MsgType::EchoReply) {
      ASSERT_EQ(f->payload.size(), payload.size());
      ++got;
    }
  }
  writer.join();
  EXPECT_TRUE(sent_all.load());
  const auto st = server.stats();
  EXPECT_EQ(st.overload_drops, 0U);
  EXPECT_GE(st.echoes, static_cast<std::uint64_t>(kRequests));
  server.shutdown();
  server.join();
}

TEST(Backpressure, BroadcastToStuckClientHitsHardLimitAndDropsIt) {
  auto cfg = fast_server_config();
  cfg.idle_timeout = 5000ms;
  cfg.limits.send_hard_limit = 512 * 1024;
  TcpServer server(cfg);
  server.start();

  RawClient stuck(server.port());
  set_buffer_sizes(stuck.fd(), 0, 4096);
  stuck.hello();
  ASSERT_TRUE(stuck.read_until(MsgType::HelloAck));
  RawClient healthy(server.port());
  healthy.hello(2);
  ASSERT_TRUE(healthy.read_until(MsgType::HelloAck));

  // Broadcast ~8 MB. The healthy client drains concurrently; the stuck one does not.
  std::atomic<int> healthy_got{0};
  std::atomic<bool> done{false};
  std::thread reader([&] {
    while (!done) {
      auto f = healthy.read_frame(100);
      if (f && f->type == MsgType::Command) ++healthy_got;
    }
  });
  const std::vector<std::uint8_t> blob(64 * 1024, 1);
  for (int i = 0; i < 128; ++i) {
    server.loop().post([&server, blob] { server.broadcast(MsgType::Command, blob); });
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_TRUE(eventually([&] { return server.stats().overload_drops == 1; }, 5000));
  EXPECT_TRUE(stuck.wait_closed(3000));
  EXPECT_TRUE(eventually([&] { return healthy_got.load() == 128; }, 5000))
      << healthy_got.load() << " drops=" << server.stats().overload_drops;
  done = true;
  reader.join();
  server.shutdown();
  server.join();
}

TEST(Backpressure, ClientSendRefusesWhenQueueIsFull) {
  // The peer answers HELLO and then never reads: kernel buffers fill, then the
  // client's own queue reaches its hard limit and send() must refuse.
  MuteServer mute;
  auto ccfg = fast_client_config(mute.port());
  ccfg.limits.send_hard_limit = 256 * 1024;
  ccfg.idle_timeout = 10000ms;
  TcpClient client(ccfg);
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  const std::vector<std::uint8_t> blob(32 * 1024, 2);
  int accepted = 0;
  bool refused = false;
  for (int i = 0; i < 2000 && !refused; ++i) {
    if (client.send(MsgType::EchoRequest, blob)) {
      ++accepted;
    } else {
      refused = true;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(200));  // let the loop flush
  }
  EXPECT_TRUE(refused) << "accepted " << accepted << " x 32 KiB without refusing";
  EXPECT_GT(accepted, 8);  // the kernel buffers absorbed something first
  EXPECT_GT(client.stats().send_rejected, 0U);
  client.stop();
}
