#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "rtn/byte_order.hpp"
#include "rtn/messages.hpp"

using namespace rtn;

TEST(ByteOrder, IntegersAreBigEndianOnTheWire) {
  std::uint8_t b[8] = {};
  put_u16(b, 0x1234);
  EXPECT_EQ(b[0], 0x12);
  EXPECT_EQ(b[1], 0x34);
  put_u32(b, 0xA1B2C3D4U);
  EXPECT_EQ(b[0], 0xA1);
  EXPECT_EQ(b[3], 0xD4);
  put_u64(b, 0x0102030405060708ULL);
  for (int i = 0; i < 8; ++i) EXPECT_EQ(b[i], i + 1);
}

TEST(ByteOrder, RoundTripExtremes) {
  std::uint8_t b[8] = {};
  for (std::uint16_t v : {std::uint16_t{0}, std::uint16_t{1}, std::uint16_t{0xFFFF}}) {
    put_u16(b, v);
    EXPECT_EQ(get_u16(b), v);
  }
  for (std::uint32_t v : {0U, 1U, 0x80000000U, 0xFFFFFFFFU}) {
    put_u32(b, v);
    EXPECT_EQ(get_u32(b), v);
  }
  for (std::uint64_t v : {0ULL, 0xFFFFFFFFFFFFFFFFULL, 0x8000000000000001ULL}) {
    put_u64(b, v);
    EXPECT_EQ(get_u64(b), v);
  }
}

TEST(ByteOrder, FloatsKeepTheirBits) {
  std::uint8_t b[4] = {};
  put_f32(b, 1.0F);  // 0x3F800000
  EXPECT_EQ(b[0], 0x3F);
  EXPECT_EQ(b[1], 0x80);
  for (float f : {0.0F, -0.0F, 3.14159F, -1e-30F, std::numeric_limits<float>::max(),
                  std::numeric_limits<float>::infinity()}) {
    put_f32(b, f);
    const float g = get_f32(b);
    EXPECT_EQ(std::signbit(g), std::signbit(f));
    EXPECT_EQ(g, f);
  }
  put_f32(b, std::numeric_limits<float>::quiet_NaN());
  EXPECT_TRUE(std::isnan(get_f32(b)));
}

TEST(ByteOrder, ReaderNeverReadsPastEnd) {
  const std::uint8_t b[3] = {1, 2, 3};
  ByteReader r(b, sizeof b);
  std::uint32_t v = 0;
  EXPECT_FALSE(r.u32(v));
  std::uint16_t h = 0;
  EXPECT_TRUE(r.u16(h));
  EXPECT_EQ(h, 0x0102);
  EXPECT_FALSE(r.u16(h));
  EXPECT_EQ(r.remaining(), 1U);
}

TEST(Messages, HelloRoundTripAndRejectsTrailingBytes) {
  Hello h{42, 47123, "op-console"};
  auto bytes = h.encode();
  Hello out;
  ASSERT_TRUE(out.decode(bytes));
  EXPECT_EQ(out.client_id, 42U);
  EXPECT_EQ(out.udp_port, 47123);
  EXPECT_EQ(out.name, "op-console");
  bytes.push_back(0);
  EXPECT_FALSE(out.decode(bytes));
  bytes.resize(5);
  EXPECT_FALSE(out.decode(bytes));
}

TEST(Messages, CommandAndAckRoundTrip) {
  const Command c = Command::set_velocity(0.5F, -0.25F);
  Command d;
  ASSERT_TRUE(d.decode(c.encode()));
  EXPECT_EQ(d.id, CommandId::SetVelocity);
  ByteReader r(d.args.data(), d.args.size());
  float vx = 0, wz = 0;
  ASSERT_TRUE(r.f32(vx) && r.f32(wz));
  EXPECT_FLOAT_EQ(vx, 0.5F);
  EXPECT_FLOAT_EQ(wz, -0.25F);

  CommandAck a{0xFFFFFFFFU, CommandStatus::BadArguments};
  CommandAck b;
  ASSERT_TRUE(b.decode(a.encode()));
  EXPECT_EQ(b.acked_seq, 0xFFFFFFFFU);
  EXPECT_EQ(b.status, CommandStatus::BadArguments);
}
