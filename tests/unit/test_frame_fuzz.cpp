// Randomised framing tests: random payloads, random read splits, random
// corruption. Seeds are fixed so a failure is reproducible; set RTN_FUZZ_ITERS
// to run longer.
#include <gtest/gtest.h>

#include <cstdlib>
#include <random>
#include <vector>

#include "rtn/frame.hpp"

using namespace rtn;

namespace {

int iterations(int dflt) {
  if (const char* e = std::getenv("RTN_FUZZ_ITERS")) return std::max(1, std::atoi(e));
  return dflt;
}

struct Built {
  std::vector<std::uint8_t> stream;
  std::vector<std::vector<std::uint8_t>> payloads;
};

Built build_stream(std::mt19937& rng, int frames, std::size_t max_payload) {
  Built b;
  std::uniform_int_distribution<std::size_t> len(0, max_payload);
  std::uniform_int_distribution<int> byte(0, 255);
  std::uniform_int_distribution<int> type(1, 10);
  for (int i = 0; i < frames; ++i) {
    std::vector<std::uint8_t> p(len(rng));
    for (auto& x : p) x = static_cast<std::uint8_t>(byte(rng));
    encode_frame_into(b.stream, static_cast<MsgType>(type(rng)), static_cast<std::uint32_t>(i), p.data(),
                      p.size());
    b.payloads.push_back(std::move(p));
  }
  return b;
}

}  // namespace

TEST(FrameFuzz, RandomSplitsAlwaysReassemble) {
  std::mt19937 rng(12345);
  const int iters = iterations(300);
  for (int it = 0; it < iters; ++it) {
    const Built b = build_stream(rng, 1 + static_cast<int>(rng() % 40), 3000);
    FrameDecoder d;
    std::size_t pos = 0;
    std::size_t got = 0;
    Frame f;
    while (pos < b.stream.size()) {
      const std::size_t chunk = std::min<std::size_t>(1 + rng() % 700, b.stream.size() - pos);
      d.feed(b.stream.data() + pos, chunk);
      pos += chunk;
      DecodeStatus st;
      while ((st = d.next(f)) == DecodeStatus::Frame) {
        ASSERT_LT(got, b.payloads.size());
        ASSERT_EQ(f.seq, got);
        ASSERT_EQ(f.payload, b.payloads[got]);
        ++got;
      }
      ASSERT_EQ(st, DecodeStatus::NeedMore);
    }
    ASSERT_EQ(got, b.payloads.size());
    ASSERT_EQ(d.buffered(), 0U);
  }
}

TEST(FrameFuzz, CorruptionIsDetectedNeverMisdelivered) {
  // Flip one random bit somewhere in a stream. Frames before the corrupted one
  // must decode intact; the corrupted frame must never be delivered with
  // altered content (it is rejected, or, if the length field was hit, the
  // decoder waits for bytes that never come). Nothing may crash.
  std::mt19937 rng(777);
  const int iters = iterations(2000);
  int rejected = 0;
  int stalled = 0;
  for (int it = 0; it < iters; ++it) {
    Built b = build_stream(rng, 1 + static_cast<int>(rng() % 8), 200);
    const std::size_t bit = rng() % (b.stream.size() * 8);
    b.stream[bit / 8] ^= static_cast<std::uint8_t>(1U << (bit % 8));

    FrameDecoder d(4096);
    std::size_t pos = 0;
    std::size_t good = 0;
    bool error = false;
    Frame f;
    while (pos < b.stream.size() && !error) {
      const std::size_t chunk = std::min<std::size_t>(1 + rng() % 64, b.stream.size() - pos);
      d.feed(b.stream.data() + pos, chunk);
      pos += chunk;
      DecodeStatus st;
      while ((st = d.next(f)) == DecodeStatus::Frame) {
        ASSERT_LT(good, b.payloads.size());
        ASSERT_EQ(f.payload, b.payloads[good]) << "corrupted frame was delivered, iter " << it;
        ++good;
      }
      error = (st == DecodeStatus::Error);
    }
    ASSERT_LT(good, b.payloads.size()) << "corruption went unnoticed, iter " << it;
    if (error) {
      ++rejected;
    } else {
      ++stalled;
    }
  }
  // Almost every flip is caught outright; length-field flips stall instead.
  EXPECT_GT(rejected, stalled);
}

TEST(FrameFuzz, RandomGarbageNeverCrashesOrAllocatesUnbounded) {
  std::mt19937 rng(4242);
  const int iters = iterations(2000);
  for (int it = 0; it < iters; ++it) {
    std::vector<std::uint8_t> junk(rng() % 512);
    for (auto& x : junk) x = static_cast<std::uint8_t>(rng());
    if (junk.size() >= 2 && (rng() % 2) == 0) {  // half the time, start with valid magic
      junk[0] = 0x52;
      junk[1] = 0x54;
      if (junk.size() >= 3) junk[2] = kProtocolVersion;
    }
    FrameDecoder d(1024);
    d.feed(junk.data(), junk.size());
    Frame f;
    DecodeStatus st;
    int frames = 0;
    while ((st = d.next(f)) == DecodeStatus::Frame) ++frames;
    EXPECT_LE(d.buffered(), junk.size());
    EXPECT_LE(d.buffered(), 1024U + kFrameHeaderSize);
    (void)frames;
  }
}
