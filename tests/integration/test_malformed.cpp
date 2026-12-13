#include <gtest/gtest.h>
#include <sys/socket.h>

#include <random>

#include "rtn/byte_order.hpp"
#include "test_util.hpp"

using namespace rtn;
using namespace rtn::test;
using namespace std::chrono_literals;

namespace {

// After any abuse, the server must still serve a well-behaved client.
void expect_server_healthy(std::uint16_t port) {
  RawClient ok(port);
  ok.hello(77);
  ASSERT_TRUE(ok.read_until(MsgType::HelloAck).has_value());
  ok.send_frame(MsgType::EchoRequest, {9, 9, 9});
  auto r = ok.read_until(MsgType::EchoReply);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(r->payload, (std::vector<std::uint8_t>{9, 9, 9}));
}

}  // namespace

TEST(Malformed, GarbageBytesAreRejected) {
  TcpServer server(fast_server_config());
  server.start();
  {
    RawClient c(server.port());
    c.send_bytes({'G', 'E', 'T', ' ', '/', ' ', 'H', 'T', 'T', 'P', '/', '1', '.', '1', '\r', '\n'});
    EXPECT_TRUE(c.wait_closed());
  }
  EXPECT_TRUE(eventually([&] { return server.stats().protocol_errors == 1; }));
  expect_server_healthy(server.port());
  server.shutdown();
  server.join();
}

TEST(Malformed, BadCrcGetsErrorFrameThenClose) {
  TcpServer server(fast_server_config());
  server.start();
  RawClient c(server.port());
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  auto bad = encode_frame(MsgType::EchoRequest, 1, {1, 2, 3});
  bad.back() ^= 0xFF;  // corrupt the payload
  c.send_bytes(bad);
  auto err = c.read_until(MsgType::Error);
  ASSERT_TRUE(err);
  ErrorMsg e;
  ASSERT_TRUE(e.decode(err->payload));
  EXPECT_EQ(e.code, ErrorCode::ProtocolError);
  EXPECT_EQ(e.text, "crc mismatch");
  EXPECT_TRUE(c.wait_closed());
  expect_server_healthy(server.port());
  server.shutdown();
  server.join();
}

TEST(Malformed, OversizeLengthIsRejectedWithoutWaitingForPayload) {
  auto cfg = fast_server_config();
  cfg.limits.max_payload = 64 * 1024;
  TcpServer server(cfg);
  server.start();
  RawClient c(server.port());
  c.hello();
  ASSERT_TRUE(c.read_until(MsgType::HelloAck));
  auto hdr = encode_frame(MsgType::EchoRequest, 1, {});
  put_u32(&hdr[12], 512U * 1024U * 1024U);  // claims 512 MiB
  c.send_bytes(hdr);                          // header only
  auto err = c.read_until(MsgType::Error, 1000);
  ASSERT_TRUE(err);
  ErrorMsg e;
  ASSERT_TRUE(e.decode(err->payload));
  EXPECT_EQ(e.text, "payload too large");
  EXPECT_TRUE(c.wait_closed());
  server.shutdown();
  server.join();
}

TEST(Malformed, TruncatedFrameThenDisconnect) {
  TcpServer server(fast_server_config());
  server.start();
  {
    RawClient c(server.port());
    c.hello();
    ASSERT_TRUE(c.read_until(MsgType::HelloAck));
    auto f = encode_frame(MsgType::EchoRequest, 1, std::vector<std::uint8_t>(100, 1));
    f.resize(50);
    c.send_bytes(f);
  }  // close mid-frame
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }));
  expect_server_healthy(server.port());
  server.shutdown();
  server.join();
}

TEST(Malformed, RandomAbuseFromManyConnectionsDoesNotCrash) {
  TcpServer server(fast_server_config());
  server.start();
  std::mt19937 rng(2024);
  for (int i = 0; i < 100; ++i) {
    RawClient c(server.port());
    if (i % 2 == 0) {
      c.hello(static_cast<std::uint32_t>(i + 1));
    }
    // Valid header prefix, random rest; or pure noise; or a valid frame with a random flipped bit.
    std::vector<std::uint8_t> bytes;
    switch (i % 3) {
      case 0:
        bytes.resize(rng() % 300);
        for (auto& b : bytes) b = static_cast<std::uint8_t>(rng());
        break;
      case 1:
        bytes = encode_frame(MsgType::EchoRequest, 1, std::vector<std::uint8_t>(rng() % 200, 3));
        bytes[rng() % bytes.size()] ^= static_cast<std::uint8_t>(1U << (rng() % 8));
        break;
      default:
        bytes = {0x52, 0x54, kProtocolVersion};
        for (int k = 0; k < 40; ++k) bytes.push_back(static_cast<std::uint8_t>(rng()));
        break;
    }
    c.send_bytes(bytes);
    if (i % 5 == 0) ::shutdown(c.fd(), SHUT_WR);
  }
  expect_server_healthy(server.port());
  EXPECT_TRUE(eventually([&] { return server.active_sessions() == 0; }, 5000));
  const auto st = server.stats();
  EXPECT_EQ(st.accepted, 101U);
  EXPECT_GT(st.protocol_errors + st.handshake_failures + st.sequence_errors, 50U);
  server.shutdown();
  server.join();
}
