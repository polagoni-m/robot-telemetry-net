#include <gtest/gtest.h>

#include "rtn/byte_order.hpp"
#include "rtn/telemetry.hpp"
#include "rtn/udp.hpp"

using namespace rtn;

TEST(Telemetry, PacketIsExactly64BytesAndRoundTrips) {
  TelemetrySample s;
  s.source_id = 7;
  s.seq = 0xFFFFFFFFU;
  s.t_send_ns = 0x0123456789ABCDEFULL;
  s.x = 1.5F;
  s.y = -2.25F;
  s.z = 0.0F;
  s.yaw = 3.0F;
  s.vx = 0.5F;
  s.vy = 0.0F;
  s.wz = -0.1F;
  s.battery_mv = 24100;
  s.status = 0x0001;
  const Packet p = encode_telemetry(s);
  static_assert(sizeof(p) == 64, "fixed size");
  EXPECT_EQ(get_u16(p.data()), kTelemetryMagic);
  EXPECT_EQ(get_u32(p.data() + 8), 0xFFFFFFFFU);
  auto d = decode_telemetry(p.data(), p.size());
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->source_id, 7U);
  EXPECT_EQ(d->seq, 0xFFFFFFFFU);
  EXPECT_EQ(d->t_send_ns, s.t_send_ns);
  EXPECT_EQ(d->x, 1.5F);
  EXPECT_EQ(d->y, -2.25F);
  EXPECT_EQ(d->yaw, 3.0F);
  EXPECT_EQ(d->wz, -0.1F);
  EXPECT_EQ(d->battery_mv, 24100);
  EXPECT_EQ(d->status, 1);
}

TEST(Telemetry, RejectsWrongSizeMagicVersionAndCrc) {
  Packet p = encode_telemetry(TelemetrySample{});
  PacketError e{};
  EXPECT_FALSE(decode_telemetry(p.data(), 63, &e));
  EXPECT_EQ(e, PacketError::Size);
  for (std::size_t i = 0; i < p.size(); ++i) {
    Packet q = p;
    q[i] ^= 0x40;
    EXPECT_FALSE(decode_telemetry(q.data(), q.size(), &e)) << "byte " << i;
    EXPECT_NE(e, PacketError::None);
  }
}

TEST(Telemetry, AnnounceRoundTripAndKindCheck) {
  Announce a{3, 9, 47100, 0, "robot-alpha-with-a-very-long-name-that-gets-cut"};
  const Packet p = encode_announce(a);
  auto d = decode_announce(p.data(), p.size());
  ASSERT_TRUE(d.has_value());
  EXPECT_EQ(d->tcp_port, 47100);
  EXPECT_EQ(d->name.size(), 32U);
  EXPECT_EQ(d->name, a.name.substr(0, 32));
  PacketError e{};
  EXPECT_FALSE(decode_telemetry(p.data(), p.size(), &e));  // announce is not telemetry
  EXPECT_EQ(e, PacketError::Kind);
}

TEST(Telemetry, ReceiverCountsBadPacketsAndLatency) {
  TelemetryReceiver r("127.0.0.1", 0);
  TelemetrySample s;
  for (std::uint32_t i = 0; i < 10; ++i) {
    if (i == 4) continue;  // lost
    s.seq = i;
    s.t_send_ns = 1000;
    const Packet p = encode_telemetry(s);
    r.on_datagram(p.data(), p.size(), 1000 + 50'000);  // 50 us one-way
  }
  const std::uint8_t junk[10] = {};
  r.on_datagram(junk, sizeof junk, 0);
  const auto st = r.stats();
  EXPECT_EQ(st.datagrams, 10U);
  EXPECT_EQ(st.bad_packets, 1U);
  EXPECT_EQ(st.seq.lost, 1U);
  EXPECT_EQ(st.one_way.count, 9U);
  EXPECT_DOUBLE_EQ(st.one_way.p50_us, 50.0);
  ASSERT_TRUE(r.last().has_value());
  EXPECT_EQ(r.last()->seq, 9U);
}

TEST(Telemetry, ReceiverShowsTheRestartedSenderAndIgnoresItsOldPackets) {
  TelemetryReceiver r("127.0.0.1", 0);
  const auto packet = [](std::uint32_t seq, std::uint64_t t_send_ns, float x, std::uint16_t status) {
    TelemetrySample s;
    s.seq = seq;
    s.t_send_ns = t_send_ns;
    s.x = x;
    s.status = status;
    return encode_telemetry(s);
  };
  const auto feed = [&](const Packet& p, std::uint64_t now) { r.on_datagram(p.data(), p.size(), now); };
  for (std::uint32_t i = 0; i < 500; ++i)
    feed(packet(i, 1'000'000 + i * 1000, 5.0F, 1), 1'000'500 + i * 1000);
  feed(packet(0, 2'000'000, 0.0F, 0), 2'000'500);
  ASSERT_TRUE(r.last().has_value());
  EXPECT_EQ(r.last()->seq, 0U);
  EXPECT_EQ(r.last()->x, 0.0F);
  EXPECT_EQ(r.last()->status, 0);
  feed(packet(499, 1'499'000, 5.0F, 1), 2'000'600);  // duplicate from the previous run
  EXPECT_EQ(r.last()->status, 0);
  feed(packet(1, 2'001'000, 0.5F, 1), 2'001'500);
  EXPECT_EQ(r.last()->x, 0.5F);
  EXPECT_EQ(r.last()->status, 1);
  EXPECT_EQ(r.stats().seq.lost, 0U);
  EXPECT_EQ(r.stats().one_way.count, 502U);
}
