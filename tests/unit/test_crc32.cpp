#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "rtn/crc32.hpp"

TEST(Crc32, StandardCheckValue) {
  const char* s = "123456789";
  EXPECT_EQ(rtn::crc32(s, std::strlen(s)), 0xCBF43926U);
}

TEST(Crc32, EmptyInputIsZero) {
  EXPECT_EQ(rtn::crc32("", 0), 0U);
}

TEST(Crc32, KnownVectors) {
  const std::string fox = "The quick brown fox jumps over the lazy dog";
  EXPECT_EQ(rtn::crc32(fox.data(), fox.size()), 0x414FA339U);
  const std::uint8_t a = 'a';
  EXPECT_EQ(rtn::crc32(&a, 1), 0xE8B7BE43U);
}

TEST(Crc32, IncrementalMatchesOneShot) {
  std::vector<std::uint8_t> data(1000);
  for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 31 + 7);
  const std::uint32_t whole = rtn::crc32(data.data(), data.size());
  for (std::size_t split : {0U, 1U, 17U, 500U, 999U, 1000U}) {
    std::uint32_t c = rtn::crc32_update(0, data.data(), split);
    c = rtn::crc32_update(c, data.data() + split, data.size() - split);
    EXPECT_EQ(c, whole) << "split=" << split;
  }
}

TEST(Crc32, DetectsEverySingleBitFlip) {
  std::vector<std::uint8_t> data(64, 0x5A);
  const std::uint32_t ref = rtn::crc32(data.data(), data.size());
  for (std::size_t bit = 0; bit < data.size() * 8; ++bit) {
    data[bit / 8] ^= static_cast<std::uint8_t>(1U << (bit % 8));
    EXPECT_NE(rtn::crc32(data.data(), data.size()), ref);
    data[bit / 8] ^= static_cast<std::uint8_t>(1U << (bit % 8));
  }
}
