#include <gtest/gtest.h>

#include <vector>

#include "rtn/byte_order.hpp"
#include "rtn/frame.hpp"

using namespace rtn;

namespace {
std::vector<std::uint8_t> payload_of(std::size_t n, std::uint8_t seed = 1) {
  std::vector<std::uint8_t> p(n);
  for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<std::uint8_t>(seed + i * 13);
  return p;
}
}  // namespace

TEST(Frame, HeaderLayoutMatchesSpec) {
  const auto bytes = encode_frame(MsgType::Command, 0x01020304U, payload_of(5), 0xABCD);
  ASSERT_EQ(bytes.size(), kFrameHeaderSize + 5);
  EXPECT_EQ(get_u16(&bytes[0]), kFrameMagic);
  EXPECT_EQ(bytes[2], kProtocolVersion);
  EXPECT_EQ(bytes[3], static_cast<std::uint8_t>(MsgType::Command));
  EXPECT_EQ(get_u16(&bytes[4]), 0xABCD);
  EXPECT_EQ(get_u16(&bytes[6]), 0);
  EXPECT_EQ(get_u32(&bytes[8]), 0x01020304U);
  EXPECT_EQ(get_u32(&bytes[12]), 5U);
}

TEST(Frame, RoundTripVariousSizes) {
  for (std::size_t n : {0U, 1U, 19U, 20U, 21U, 1000U, 65536U, 1U << 20}) {
    const auto p = payload_of(n, static_cast<std::uint8_t>(n));
    const auto bytes = encode_frame(MsgType::EchoRequest, 7, p);
    FrameDecoder d;
    d.feed(bytes.data(), bytes.size());
    Frame f;
    ASSERT_EQ(d.next(f), DecodeStatus::Frame) << n;
    EXPECT_EQ(f.type, MsgType::EchoRequest);
    EXPECT_EQ(f.seq, 7U);
    EXPECT_EQ(f.payload, p);
    EXPECT_EQ(d.next(f), DecodeStatus::NeedMore);
    EXPECT_EQ(d.buffered(), 0U);
  }
}

TEST(Frame, ReassemblesWhenFedOneByteAtATime) {
  std::vector<std::uint8_t> stream;
  std::vector<std::vector<std::uint8_t>> payloads;
  for (std::uint32_t i = 0; i < 20; ++i) {
    payloads.push_back(payload_of(i * 7, static_cast<std::uint8_t>(i)));
    encode_frame_into(stream, MsgType::Command, i, payloads.back().data(), payloads.back().size());
  }
  FrameDecoder d;
  std::vector<Frame> got;
  Frame f;
  for (std::uint8_t byte : stream) {
    d.feed(&byte, 1);
    DecodeStatus st;
    while ((st = d.next(f)) == DecodeStatus::Frame) got.push_back(f);
    ASSERT_NE(st, DecodeStatus::Error);
  }
  ASSERT_EQ(got.size(), payloads.size());
  for (std::size_t i = 0; i < got.size(); ++i) {
    EXPECT_EQ(got[i].seq, i);
    EXPECT_EQ(got[i].payload, payloads[i]);
  }
}

TEST(Frame, ManyFramesInOneChunk) {
  std::vector<std::uint8_t> stream;
  for (std::uint32_t i = 0; i < 1000; ++i) {
    const auto p = payload_of(i % 64);
    encode_frame_into(stream, MsgType::Heartbeat, i, p.data(), p.size());
  }
  FrameDecoder d;
  d.feed(stream.data(), stream.size());
  Frame f;
  std::uint32_t n = 0;
  while (d.next(f) == DecodeStatus::Frame) EXPECT_EQ(f.seq, n++);
  EXPECT_EQ(n, 1000U);
}

TEST(Frame, RejectsBadMagicEarly) {
  const std::uint8_t junk[2] = {'G', 'E'};  // e.g. an HTTP client connecting by mistake
  FrameDecoder d;
  d.feed(junk, 2);
  Frame f;
  EXPECT_EQ(d.next(f), DecodeStatus::Error);
  EXPECT_EQ(d.error(), DecodeError::BadMagic);
}

TEST(Frame, RejectsBadVersionTypeAndReserved) {
  struct Case {
    std::size_t offset;
    std::uint8_t value;
    DecodeError expect;
  };
  for (const Case& c : {Case{2, 2, DecodeError::BadVersion}, Case{3, 0, DecodeError::UnknownType},
                        Case{3, 99, DecodeError::UnknownType}, Case{7, 1, DecodeError::BadReserved}}) {
    auto bytes = encode_frame(MsgType::Command, 0, payload_of(4));
    bytes[c.offset] = c.value;
    FrameDecoder d;
    d.feed(bytes.data(), bytes.size());
    Frame f;
    EXPECT_EQ(d.next(f), DecodeStatus::Error);
    EXPECT_EQ(d.error(), c.expect);
  }
}

TEST(Frame, RejectsOversizeLengthBeforeBufferingPayload) {
  auto bytes = encode_frame(MsgType::Command, 0, {});
  put_u32(&bytes[12], 0xFFFFFFF0U);
  FrameDecoder d(1024);
  d.feed(bytes.data(), bytes.size());  // only the header: no 4 GB allocation happens
  Frame f;
  EXPECT_EQ(d.next(f), DecodeStatus::Error);
  EXPECT_EQ(d.error(), DecodeError::PayloadTooLarge);
}

TEST(Frame, DetectsCorruptedPayloadAndHeader) {
  // flags, seq, crc and two payload bytes; the length field is covered elsewhere.
  for (std::size_t pos : {4U, 9U, 17U, 20U, 35U}) {
    auto bytes = encode_frame(MsgType::Command, 5, payload_of(16));
    bytes[pos] ^= 0x01;
    FrameDecoder d;
    d.feed(bytes.data(), bytes.size());
    Frame f;
    EXPECT_EQ(d.next(f), DecodeStatus::Error) << pos;
    EXPECT_EQ(d.error(), DecodeError::BadCrc) << pos;
  }
}

TEST(Frame, ErrorIsStickyUntilReset) {
  const std::uint8_t junk[4] = {0, 0, 0, 0};
  FrameDecoder d;
  d.feed(junk, 4);
  Frame f;
  EXPECT_EQ(d.next(f), DecodeStatus::Error);
  const auto good = encode_frame(MsgType::Bye, 0, {});
  d.feed(good.data(), good.size());
  EXPECT_EQ(d.next(f), DecodeStatus::Error);
  d.reset();
  d.feed(good.data(), good.size());
  EXPECT_EQ(d.next(f), DecodeStatus::Frame);
  EXPECT_EQ(f.type, MsgType::Bye);
}

TEST(Frame, SequenceNumberWrapsInHeader) {
  const auto bytes = encode_frame(MsgType::Heartbeat, 0xFFFFFFFFU, {});
  FrameDecoder d;
  d.feed(bytes.data(), bytes.size());
  Frame f;
  ASSERT_EQ(d.next(f), DecodeStatus::Frame);
  EXPECT_EQ(f.seq, 0xFFFFFFFFU);
}
