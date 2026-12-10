#include "storage/snapshot.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

namespace ledger::storage {
namespace {

using currency::kEUR;
using currency::kUSD;

IdempotencyKey key(std::uint64_t n) { return {.hi = 0x5A, .lo = n}; }

// A state with every kind of content: both currencies, a negative balance, transfers,
// and recorded failures as well as successes.
LedgerState sample_state() {
  Ledger ledger;
  EXPECT_EQ(ledger.create_account({.id = 1, .currency = kUSD, .allow_negative = true}), Status::kOk);
  EXPECT_EQ(ledger.create_account({.id = 2, .currency = kUSD}), Status::kOk);
  EXPECT_EQ(ledger.create_account({.id = 3, .currency = kEUR}), Status::kOk);
  EXPECT_EQ(ledger.transfer({key(1), 1, 2, 500, kUSD}, 10).status, Status::kOk);
  EXPECT_EQ(ledger.transfer({key(2), 2, 1, 9'999, kUSD}, 20).status, Status::kInsufficientFunds);
  EXPECT_EQ(ledger.transfer({key(3), 2, 3, 1, kUSD}, 30).status, Status::kCurrencyMismatch);
  EXPECT_EQ(ledger.transfer({key(4), 2, 77, 1, kUSD}, 40).status, Status::kAccountNotFound);
  EXPECT_EQ(ledger.transfer({key(5), 2, 1, 100, kUSD}, 5).status, Status::kOk);  // clock went back
  return ledger.state();
}

TEST(SnapshotTest, RoundTrips) {
  const LedgerState state = sample_state();
  const std::optional<DecodedSnapshot> decoded = decode_snapshot(encode_snapshot(state, 42));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(decoded->covered_lsn, 42u);
  EXPECT_TRUE(decoded->state == state);
}

TEST(SnapshotTest, EmptyStateRoundTrips) {
  const std::optional<DecodedSnapshot> decoded = decode_snapshot(encode_snapshot(LedgerState{}, 0));
  ASSERT_TRUE(decoded.has_value());
  EXPECT_TRUE(decoded->state == LedgerState{});
}

// The same state must always produce the same bytes, whatever the hash maps'
// insertion history (rule R7).
TEST(SnapshotTest, EncodingIsDeterministic) {
  const LedgerState a = sample_state();
  LedgerState b;
  b.transfers = a.transfers;
  b.last_timestamp = a.last_timestamp;
  b.idempotency.reserve(512);
  std::vector<AccountId> ids;
  for (const auto& entry : a.accounts) ids.push_back(entry.first);
  std::sort(ids.rbegin(), ids.rend());
  for (AccountId id : ids) b.accounts.emplace(id, a.accounts.at(id));
  for (const auto& entry : a.idempotency) b.idempotency.emplace(entry.first, entry.second);
  EXPECT_EQ(encode_snapshot(a, 7), encode_snapshot(b, 7));
}

TEST(SnapshotTest, EverySingleBitFlipIsRejected) {
  const std::vector<std::byte> bytes = encode_snapshot(sample_state(), 9);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::vector<std::byte> damaged = bytes;
      damaged[i] ^= static_cast<std::byte>(1 << bit);
      EXPECT_FALSE(decode_snapshot(damaged).has_value()) << "byte " << i << " bit " << bit;
    }
  }
}

TEST(SnapshotTest, EveryTruncationIsRejected) {
  const std::vector<std::byte> bytes = encode_snapshot(sample_state(), 9);
  for (std::size_t len = 0; len < bytes.size(); ++len) {
    const std::vector<std::byte> prefix(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(len));
    EXPECT_FALSE(decode_snapshot(prefix).has_value()) << "length " << len;
  }
}

}  // namespace
}  // namespace ledger::storage
