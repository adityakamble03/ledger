#include "storage/wal.h"

#include <gtest/gtest.h>

#include <vector>

#include "storage/bytes.h"
#include "storage/crc32c.h"

namespace ledger::storage {
namespace {

WalRecord transfer_record(Lsn lsn, Lsn durable) {
  return WalRecord{
      .lsn = lsn,
      .durable_lsn = durable,
      .command = TransferCommand{.request = {.key = {0xAB, lsn},
                                             .debit_account = 1,
                                             .credit_account = 2,
                                             .amount = 12345,
                                             .currency = currency::kUSD},
                                 .now = -7}};  // negative values must round-trip too
}

WalRecord create_record(Lsn lsn, Lsn durable) {
  return WalRecord{
      .lsn = lsn,
      .durable_lsn = durable,
      .command = CreateAccountCommand{
          .spec = {.id = 0xFFFFFFFFFFFFFFFFULL, .currency = currency::kJPY, .allow_negative = true}}};
}

TEST(WalTest, RecordsRoundTripBackToBack) {
  const std::vector<WalRecord> records = {create_record(1, 0), transfer_record(2, 0),
                                          transfer_record(3, 2)};
  std::vector<std::byte> log;
  for (const WalRecord& r : records) append_record(log, r);

  std::size_t offset = 0;
  for (const WalRecord& want : records) {
    const std::optional<ParsedRecord> got = parse_record(log, offset);
    ASSERT_TRUE(got.has_value()) << "lsn " << want.lsn;
    EXPECT_EQ(got->record, want);
    offset += got->size;
  }
  EXPECT_EQ(offset, log.size());
  EXPECT_FALSE(parse_record(log, offset).has_value());  // end of log
}

// The CRC covers the header too, including the length, so no single bit flip
// anywhere in a record can produce a different, valid-looking record.
TEST(WalTest, EverySingleBitFlipIsRejected) {
  for (const WalRecord& r : {create_record(5, 4), transfer_record(9, 3)}) {
    std::vector<std::byte> log;
    append_record(log, r);
    for (std::size_t i = 0; i < log.size(); ++i) {
      for (int bit = 0; bit < 8; ++bit) {
        std::vector<std::byte> damaged = log;
        damaged[i] ^= static_cast<std::byte>(1 << bit);
        EXPECT_FALSE(parse_record(damaged, 0).has_value()) << "byte " << i << " bit " << bit;
      }
    }
  }
}

TEST(WalTest, EveryTruncationIsRejected) {
  std::vector<std::byte> log;
  append_record(log, transfer_record(1, 0));
  for (std::size_t len = 0; len < log.size(); ++len) {
    const std::vector<std::byte> prefix(log.begin(), log.begin() + static_cast<std::ptrdiff_t>(len));
    EXPECT_FALSE(parse_record(prefix, 0).has_value()) << "length " << len;
  }
}

TEST(WalTest, ZerosAreNotARecord) {
  const std::vector<std::byte> zeros(512);
  EXPECT_FALSE(parse_record(zeros, 0).has_value());
}

// A record must never vouch for itself: durable_lsn < lsn. Build one that
// breaks this rule with a correct CRC, and check it is still rejected.
TEST(WalTest, RecordClaimingItselfDurableIsRejected) {
  std::vector<std::byte> log;
  append_record(log, transfer_record(4, 3));
  ByteReader r(log);
  r.u32();
  const std::uint32_t payload = r.u32();
  // Overwrite durable_lsn (bytes 16..23) with 4, then recompute the CRC.
  std::vector<std::byte> forged;
  ByteWriter w(forged);
  w.u32(kWalMagic);
  w.u32(payload);
  w.u64(4);
  w.u64(4);
  w.bytes(std::span(log).subspan(kWalHeaderSize, payload));
  w.u32(crc32c(forged));
  EXPECT_FALSE(parse_record(forged, 0).has_value());
}

TEST(WalTest, SegmentNamesSortInLsnOrder) {
  EXPECT_EQ(segment_name(1), "wal-00000000000000000001");
  EXPECT_LT(segment_name(9), segment_name(10));
  EXPECT_LT(segment_name(99), segment_name(100));
  for (Lsn lsn : {Lsn{1}, Lsn{42}, Lsn{1'000'000}, UINT64_MAX}) {
    EXPECT_EQ(parse_segment_name(segment_name(lsn)), lsn);
  }
}

TEST(WalTest, NonSegmentNamesAreIgnored) {
  EXPECT_FALSE(parse_segment_name("snapshot").has_value());
  EXPECT_FALSE(parse_segment_name("snapshot.tmp").has_value());
  EXPECT_FALSE(parse_segment_name("wal-1").has_value());
  EXPECT_FALSE(parse_segment_name("wal-0000000000000000000x").has_value());
  EXPECT_FALSE(parse_segment_name("xal-00000000000000000001").has_value());
  EXPECT_FALSE(parse_segment_name("wal-99999999999999999999").has_value());  // > UINT64_MAX
}

}  // namespace
}  // namespace ledger::storage
