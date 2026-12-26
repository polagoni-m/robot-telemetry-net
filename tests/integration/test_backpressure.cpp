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
  // Fixed kernel buffers: with autotuning (up to ~4 MiB send + ~6 MiB receive)
  // the kernel alone could absorb all 9.6 MB and the writer would never block.
  cfg.rcvbuf = 256 * 1024;
  TcpServer server(cfg);
  server.start();

  RawClient slow(server.port());
  set_buffer_sizes(slow.fd(), 256 * 1024, 0);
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

TEST(Backpressure, HalfClosedClientStillGetsEveryReply) {
  // A client may send its requests, shutdown(SHUT_WR) and then read the
  // replies. EOF on the read side must not make the server drop replies that
  // are still queued in user space.
  auto cfg = fast_server_config();
  cfg.sndbuf = 16 * 1024;  // keep most replies in the server's own queue
  TcpServer server(cfg);
  server.start();

  RawClient c(server.port());
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  constexpr int kRequests = 150;  // 600 KiB of replies, below the high watermark
  const std::vector<std::uint8_t> payload(4 * 1024, 0x5A);
  for (int i = 0; i < kRequests; ++i) c.send_frame(MsgType::EchoRequest, payload);
  ASSERT_EQ(::shutdown(c.fd(), SHUT_WR), 0);

  int got = 0;
  for (;;) {
    auto f = c.read_frame(3000);
    if (!f) break;
    if (f->type == MsgType::EchoReply) ++got;
  }
  EXPECT_EQ(got, kRequests);
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  EXPECT_EQ(server.stats().forced_closes, 0U);
  server.shutdown();
  server.join();
}

TEST(Backpressure, HalfClosedClientWithReplyAboveHighWatermarkIsClosedNormally) {
  // The last reply alone passes the high watermark, so the server sees EOF and
  // pauses reading in the same step. Once the reply is flushed it must close
  // the session, not wait for the idle timeout and report an error.
  auto cfg = fast_server_config();
  cfg.sndbuf = 16 * 1024;  // the reply stays in the server's own queue
  cfg.limits.send_high_watermark = 64 * 1024;
  cfg.limits.send_low_watermark = 16 * 1024;
  TcpServer server(cfg);
  server.start();

  RawClient c(server.port());
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  const std::vector<std::uint8_t> payload(200 * 1024, 0x77);
  auto bytes = encode_frame(MsgType::EchoRequest, 1, payload);
  const std::vector<std::uint8_t> tail(bytes.end() - 100, bytes.end());
  bytes.resize(bytes.size() - tail.size());
  c.send_bytes(bytes);
  // MSG_MORE holds the tail back until the shutdown, so the end of the request
  // and the FIN reach the server together.
  ASSERT_EQ(::send(c.fd(), tail.data(), tail.size(), MSG_NOSIGNAL | MSG_MORE),
            static_cast<ssize_t>(tail.size()));
  ASSERT_EQ(::shutdown(c.fd(), SHUT_WR), 0);

  auto reply = c.read_until(MsgType::EchoReply, 3000);
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(reply->payload, payload);
  int errors = 0;
  while (auto f = c.read_frame(2000)) {
    if (f->type == MsgType::Error) ++errors;
  }
  EXPECT_EQ(errors, 0);
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  const auto st = server.stats();
  EXPECT_GE(st.read_pauses, 1U);
  EXPECT_EQ(st.timeouts, 0U);
  EXPECT_EQ(st.forced_closes, 0U);
  server.shutdown();
  server.join();
}

TEST(Backpressure, SlowReaderIsNotTimedOutWhileReadingIsPaused) {
  // While the server is not reading a client (its queue is above the high
  // watermark) the client's heartbeats stay unread in the kernel. A client
  // that keeps draining replies is alive and must not hit the idle timeout.
  auto cfg = fast_server_config();  // idle timeout 600 ms
  cfg.sndbuf = 8 * 1024;
  cfg.limits.send_high_watermark = 320 * 1024;
  cfg.limits.send_low_watermark = 64 * 1024;
  TcpServer server(cfg);
  server.start();

  RawClient c(server.port());
  // With the default receive buffer the peer's TCP window can stay closed while
  // the reader works through more than 100 KiB, and the sender only probes it
  // again after 0.2 s, then 0.4 s: no visible progress for longer than this
  // test's idle timeout.
  set_buffer_sizes(c.fd(), 0, 32 * 1024);
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));

  constexpr int kRequests = 80;
  const std::vector<std::uint8_t> payload(8 * 1024, 0x3C);
  std::atomic<bool> done{false};
  std::thread writer([&] {
    for (int i = 0; i < kRequests; ++i) c.send_frame(MsgType::EchoRequest, payload);
    ByteWriter w;
    w.u64(0);
    const auto hb = w.take();
    while (!done) {  // heartbeats, like TcpClient sends
      c.send_frame(MsgType::Heartbeat, hb);
      std::this_thread::sleep_for(50ms);
    }
  });
  int got = 0;
  while (got < kRequests) {
    auto f = c.read_frame(2000);
    if (!f) break;
    if (f->type == MsgType::EchoReply) {
      ++got;
      // ~200 KiB/s: draining 256 KiB from the high to the low watermark takes
      // ~1.3 s, longer than the idle timeout.
      std::this_thread::sleep_for(40ms);
    }
  }
  done = true;
  writer.join();
  EXPECT_EQ(got, kRequests);
  const auto st = server.stats();
  EXPECT_GE(st.read_pauses, 1U);
  EXPECT_EQ(st.timeouts, 0U);
  server.shutdown();
  server.join();
}

TEST(Backpressure, ClientRefusesPayloadAboveMaxPayload) {
  TcpServer server(fast_server_config());
  server.start();
  TcpClient client(fast_client_config(server.port()));
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  const std::vector<std::uint8_t> too_big(kDefaultMaxPayload + 1, 0);
  EXPECT_FALSE(client.send(MsgType::EchoRequest, too_big).has_value());
  // The connection is unaffected and a maximum-size frame still goes through.
  const std::vector<std::uint8_t> max_size(kDefaultMaxPayload, 0);
  EXPECT_TRUE(client.send(MsgType::EchoRequest, max_size).has_value());
  EXPECT_TRUE(eventually([&] { return server.stats().echoes == 1; }));
  EXPECT_EQ(client.state(), ClientState::Connected);
  EXPECT_EQ(server.stats().protocol_errors, 0U);
  client.stop();
  server.shutdown();
  server.join();
}

TEST(Backpressure, BytesMovingToTheSocketQueueCountAgainstTheHardLimit) {
  // Frames leave the outbox before they enter the socket queue. A send() in
  // between must still see them, or it accepts more than the hard limit and
  // the socket queue later has no room for frames that send() accepted.
  auto scfg = fast_server_config();
  scfg.heartbeat_interval = 60000ms;  // only the test's own frames use the outbox
  scfg.idle_timeout = 60000ms;
  TcpServer server(scfg);
  server.start();
  auto cfg = fast_client_config(server.port());
  cfg.heartbeat_interval = 60000ms;
  cfg.idle_timeout = 60000ms;
  cfg.limits.send_hard_limit = 64 * 1024;
  const std::vector<std::uint8_t> payload(40 * 1024, 0x42);  // two do not fit
  TcpClient* self = nullptr;
  std::atomic<int> refused{0};
  std::atomic<int> accepted{0};
  std::atomic<bool> armed{false};
  cfg.on_outbox_moved = [&] {
    if (!armed.exchange(false)) return;
    if (self->send(MsgType::EchoRequest, payload)) {
      ++accepted;
    } else {
      ++refused;
    }
  };
  TcpClient client(cfg);
  self = &client;
  client.start();
  ASSERT_TRUE(client.wait_for_state(ClientState::Connected, 3000ms));
  for (int i = 1; i <= 20; ++i) {
    armed = true;
    // May be refused at first: the server can answer before the client has
    // noted that the previous frame left its queue.
    ASSERT_TRUE(eventually([&] { return client.send(MsgType::EchoRequest, payload).has_value(); }));
    ASSERT_TRUE(eventually([&] { return refused + accepted == i && !armed; }));
    ASSERT_TRUE(eventually([&] { return server.stats().echoes >= static_cast<std::uint64_t>(i); }));
  }
  EXPECT_EQ(accepted, 0);
  EXPECT_EQ(refused, 20);
  client.stop();
  server.shutdown();
  server.join();
}

namespace {

/// Server and client for the half-close tests: the server's grace is 300 ms and
/// several hundred KiB of replies are still to be sent when the session starts to
/// close, most of them in the kernel's send buffer.
ServerConfig half_close_server_config() {
  auto cfg = fast_server_config();
  cfg.sndbuf = 200 * 1024;
  cfg.limits.send_high_watermark = 320 * 1024;
  cfg.limits.send_low_watermark = 256 * 1024;
  return cfg;
}

constexpr int kHalfCloseRequests = 4;
constexpr std::size_t kHalfClosePayload = 200 * 1024;

/// Send the requests and half-close; nothing but the HELLO_ACK has been read.
void request_and_half_close(RawClient& c, int rcvbuf) {
  set_buffer_sizes(c.fd(), 0, rcvbuf);
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  const std::vector<std::uint8_t> payload(kHalfClosePayload, 0x3A);
  for (int i = 0; i < kHalfCloseRequests; ++i) c.send_frame(MsgType::EchoRequest, payload);
  ASSERT_EQ(::shutdown(c.fd(), SHUT_WR), 0);
}

/// Read up to `chunk` bytes. Returns recv()'s result; -1 also after 2 s without data.
ssize_t read_some(int fd, std::vector<std::uint8_t>& buf, std::size_t chunk) {
  pollfd p{fd, POLLIN, 0};
  if (::poll(&p, 1, 2000) <= 0) return -1;
  buf.resize(chunk);
  return ::recv(fd, buf.data(), chunk, 0);
}

}  // namespace

TEST(Backpressure, SlowHalfClosedReaderGetsEveryReply) {
  // The replies take far longer than the closing grace. As long as the peer
  // keeps taking bytes, the server must not reset the connection.
  TcpServer server(half_close_server_config());
  server.start();
  RawClient c(server.port());
  ASSERT_NO_FATAL_FAILURE(request_and_half_close(c, 32 * 1024));

  FrameDecoder dec;
  std::vector<std::uint8_t> buf;
  int replies = 0;
  ssize_t n = 0;
  while ((n = read_some(c.fd(), buf, 4 * 1024)) > 0) {
    dec.feed(buf.data(), static_cast<std::size_t>(n));
    Frame f;
    while (dec.next(f) == DecodeStatus::Frame) {
      EXPECT_NE(f.type, MsgType::Error);
      if (f.type == MsgType::EchoReply && f.payload.size() == kHalfClosePayload) ++replies;
    }
    std::this_thread::sleep_for(15ms);  // at most ~270 KB/s
  }
  EXPECT_EQ(n, 0) << "expected a FIN, not a reset";
  EXPECT_EQ(replies, kHalfCloseRequests);
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  EXPECT_EQ(server.stats().forced_closes, 0U);
  EXPECT_EQ(server.stats().timeouts, 0U);
  server.shutdown();
  server.join();
}

TEST(Backpressure, HalfClosedPeerThatStopsReadingIsDropped) {
  auto cfg = half_close_server_config();
  cfg.limits.send_high_watermark = 4 << 20;  // no pause: closing starts right after the last request
  TcpServer server(cfg);
  server.start();
  RawClient c(server.port());
  ASSERT_NO_FATAL_FAILURE(request_and_half_close(c, 32 * 1024));
  ASSERT_TRUE(eventually([&] { return server.stats().echoes == kHalfCloseRequests; }));
  const std::uint64_t t0 = mono_ns();
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }, 5000));
  const std::uint64_t ms = (mono_ns() - t0) / 1'000'000;
  EXPECT_GE(ms, 200U);
  EXPECT_LE(ms, 1500U);  // grace 300 ms
  EXPECT_EQ(server.stats().forced_closes, 1U);
  EXPECT_EQ(server.stats().timeouts, 0U);
  server.shutdown();
  server.join();
}

TEST(Backpressure, HalfClosedPeerThatReadsTooSlowlyIsDropped) {
  // Some progress in every grace period is not enough: the session would last
  // for as long as the peer likes. Same reader as in the test above that gets
  // every reply, but the server asks for more than it takes in 300 ms.
  auto cfg = half_close_server_config();
  cfg.close_min_progress = 400 * 1024;
  TcpServer server(cfg);
  server.start();
  RawClient c(server.port());
  ASSERT_NO_FATAL_FAILURE(request_and_half_close(c, 32 * 1024));
  std::vector<std::uint8_t> buf;
  ssize_t n = 0;
  while ((n = read_some(c.fd(), buf, 4 * 1024)) > 0) std::this_thread::sleep_for(15ms);
  EXPECT_EQ(n, -1) << "expected a reset, not a FIN";
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  EXPECT_EQ(server.stats().forced_closes, 1U);
  EXPECT_EQ(server.stats().timeouts, 0U);
  server.shutdown();
  server.join();
}
