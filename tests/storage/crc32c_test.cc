#include "storage/crc32c.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string_view>
#include <vector>

namespace ledger::storage {
namespace {

std::vector<std::byte> bytes_of(std::string_view s) {
  std::vector<std::byte> out(s.size());
  std::memcpy(out.data(), s.data(), s.size());
  return out;
}

std::vector<std::byte> filled(std::size_t n, unsigned char value) {
  return std::vector<std::byte>(n, static_cast<std::byte>(value));
}

// Expected values come from an independent bitwise Python implementation. They
// match the standard CRC-32C check value and the RFC 3720 (iSCSI) B.4 vectors.
TEST(Crc32cTest, KnownVectors) {
  EXPECT_EQ(crc32c({}), 0x00000000u);
  EXPECT_EQ(crc32c(bytes_of("123456789")), 0xE3069283u);
  EXPECT_EQ(crc32c(filled(32, 0x00)), 0x8A9136AAu);
  EXPECT_EQ(crc32c(filled(32, 0xFF)), 0x62A8AB43u);

  std::vector<std::byte> ascending(32), descending(32);
  for (std::size_t i = 0; i < 32; ++i) {
    ascending[i] = static_cast<std::byte>(i);
    descending[i] = static_cast<std::byte>(31 - i);
  }
  EXPECT_EQ(crc32c(ascending), 0x46DD794Eu);
  EXPECT_EQ(crc32c(descending), 0x113FDB5Cu);
}

TEST(Crc32cTest, DetectsEverySingleBitFlip) {
  const std::vector<std::byte> data = bytes_of("a write-ahead log record payload");
  const std::uint32_t original = crc32c(data);
  for (std::size_t i = 0; i < data.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::vector<std::byte> flipped = data;
      flipped[i] ^= static_cast<std::byte>(1 << bit);
      EXPECT_NE(crc32c(flipped), original) << "byte " << i << " bit " << bit;
    }
  }
}

}  // namespace
}  // namespace ledger::storage
