// Tests for the oracle itself. An invariant checker that never fires is
// worse than none, because it reports "all clear". Each test starts from a
// consistent state, corrupts it the way a specific bug would, and asserts that
// the checker reports exactly the expected invariant.
#include "core/invariants.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <set>

namespace ledger {
namespace {

using currency::kUSD;

constexpr AccountId kBank = 1;
constexpr AccountId kAlice = 2;
constexpr AccountId kBob = 3;

IdempotencyKey key(std::uint64_t n) { return IdempotencyKey{.hi = 0xFEED, .lo = n}; }

// bank -> alice 100, then alice -> bob 30.
LedgerState consistent_state() {
  Ledger ledger;
  EXPECT_EQ(ledger.create_account({.id = kBank, .currency = kUSD, .allow_negative = true}),
            Status::kOk);
  EXPECT_EQ(ledger.create_account({.id = kAlice, .currency = kUSD}), Status::kOk);
  EXPECT_EQ(ledger.create_account({.id = kBob, .currency = kUSD}), Status::kOk);
  EXPECT_EQ(ledger.transfer({key(1), kBank, kAlice, 100, kUSD}, 1'000).status, Status::kOk);
  EXPECT_EQ(ledger.transfer({key(2), kAlice, kBob, 30, kUSD}, 2'000).status, Status::kOk);
  // A recorded failure, so the state also has a non-kOk record.
  EXPECT_EQ(ledger.transfer({key(3), kBob, kAlice, 999, kUSD}, 3'000).status,
            Status::kInsufficientFunds);
  return ledger.state();
}

std::set<Invariant> violated(const LedgerState& s) {
  std::set<Invariant> out;
  for (const Violation& v : check_invariants(s)) out.insert(v.invariant);
  return out;
}

TEST(InvariantsTest, ConsistentStateHasNoViolations) {
  const std::vector<Violation> v = check_invariants(consistent_state());
  EXPECT_TRUE(v.empty()) << format_violations(v);
}

TEST(InvariantsTest, EmptyStateHasNoViolations) {
  EXPECT_TRUE(check_invariants(LedgerState{}).empty());
}

TEST(InvariantsTest, MoneyFromNowhereBreaksConservationAndHistory) {
  LedgerState s = consistent_state();
  s.accounts[kBob].credits += 1;  // e.g. a credit applied without a transfer record
  EXPECT_EQ(violated(s),
            (std::set{Invariant::kConservation, Invariant::kBalanceMatchesHistory}));
}

TEST(InvariantsTest, HalfAppliedTransferBreaksConservation) {
  LedgerState s = consistent_state();
  // The transfer was logged and credited, but the debit was lost.
  s.accounts[kAlice].debits -= 30;
  const std::set<Invariant> v = violated(s);
  EXPECT_TRUE(v.contains(Invariant::kConservation));
  EXPECT_TRUE(v.contains(Invariant::kBalanceMatchesHistory));
}

TEST(InvariantsTest, OverdraftIsCaughtEvenWhenEverythingElseAddsUp) {
  LedgerState s = consistent_state();
  // Rewrite alice -> bob as 150 consistently everywhere: conservation, history
  // and idempotency all still hold, but alice (100 in) is now at -50.
  s.transfers[1].amount = 150;
  s.accounts[kAlice].debits = 150;
  s.accounts[kBob].credits = 150;
  s.idempotency[key(2)].request.amount = 150;
  EXPECT_EQ(violated(s), (std::set{Invariant::kNonNegativeBalance}));
}

TEST(InvariantsTest, AllowNegativeAccountsMayBeNegative) {
  const LedgerState s = consistent_state();
  ASSERT_LT(s.accounts.at(kBank).balance(), 0);
  EXPECT_FALSE(violated(s).contains(Invariant::kNonNegativeBalance));
}

TEST(InvariantsTest, DuplicateEffectForOneKeyIsCaught) {
  LedgerState s = consistent_state();
  // A retry was applied a second time: same key, new transfer, totals updated.
  Transfer dup = s.transfers[1];
  dup.id = 4;
  dup.timestamp = 4'000;
  s.transfers.push_back(dup);
  s.accounts[kAlice].debits += 30;
  s.accounts[kBob].credits += 30;
  s.last_timestamp = 4'000;
  // Ledger-level invariants still hold. Only I4 can see the duplicate.
  EXPECT_EQ(violated(s), (std::set{Invariant::kTransferLog, Invariant::kIdempotency}))
      << format_violations(check_invariants(s));
}

TEST(InvariantsTest, DuplicateEffectWithDenseIdsIsStillCaught) {
  LedgerState s = consistent_state();
  Transfer dup = s.transfers[1];
  dup.id = 3;  // dense, so I5 is satisfied
  dup.timestamp = 4'000;
  s.transfers.push_back(dup);
  s.accounts[kAlice].debits += 30;
  s.accounts[kBob].credits += 30;
  s.last_timestamp = 4'000;
  EXPECT_EQ(violated(s), (std::set{Invariant::kIdempotency}));
}

TEST(InvariantsTest, TransferWithoutRecordIsCaught) {
  LedgerState s = consistent_state();
  s.idempotency.erase(key(2));
  EXPECT_EQ(violated(s), (std::set{Invariant::kIdempotency}));
}

TEST(InvariantsTest, RecordPointingToMissingTransferIsCaught) {
  LedgerState s = consistent_state();
  s.idempotency[key(9)] = IdempotencyRecord{
      .request = {key(9), kBank, kAlice, 5, kUSD},
      .result = {.status = Status::kOk, .transfer_id = 42}};
  EXPECT_EQ(violated(s), (std::set{Invariant::kIdempotency}));
}

TEST(InvariantsTest, RecordStoredAsReplayedIsCaught) {
  LedgerState s = consistent_state();
  s.idempotency[key(3)].result.replayed = true;
  EXPECT_EQ(violated(s), (std::set{Invariant::kIdempotency}));
}

TEST(InvariantsTest, RecordedStatelessRejectionIsCaught) {
  LedgerState s = consistent_state();
  s.idempotency[key(3)].result.status = Status::kInvalidAmount;  // must never be recorded
  EXPECT_EQ(violated(s), (std::set{Invariant::kIdempotency}));
}

TEST(InvariantsTest, FailedRecordPointingToTransferIsCaught) {
  LedgerState s = consistent_state();
  s.idempotency[key(3)].result.transfer_id = 1;
  EXPECT_EQ(violated(s), (std::set{Invariant::kIdempotency}));
}

TEST(InvariantsTest, RecordWhoseRequestDiffersFromItsTransferIsCaught) {
  LedgerState s = consistent_state();
  s.idempotency[key(2)].request.credit_account = kBank;
  EXPECT_EQ(violated(s), (std::set{Invariant::kIdempotency}));
}

TEST(InvariantsTest, TimestampsGoingBackwardsAreCaught) {
  LedgerState s = consistent_state();
  s.transfers[1].timestamp = s.transfers[0].timestamp;  // not strictly increasing
  s.last_timestamp = s.transfers[1].timestamp;
  EXPECT_EQ(violated(s), (std::set{Invariant::kTransferLog}));
}

TEST(InvariantsTest, StaleLastTimestampIsCaught) {
  LedgerState s = consistent_state();
  s.last_timestamp = 0;
  EXPECT_EQ(violated(s), (std::set{Invariant::kTransferLog}));
}

TEST(InvariantsTest, GapInTransferIdsIsCaught) {
  LedgerState s = consistent_state();
  s.transfers[1].id = 5;
  s.idempotency[key(2)].result.transfer_id = 5;
  const std::set<Invariant> v = violated(s);
  EXPECT_TRUE(v.contains(Invariant::kTransferLog));
}

TEST(InvariantsTest, TransferToUnknownAccountIsCaught) {
  LedgerState s = consistent_state();
  s.accounts.erase(kBob);
  EXPECT_TRUE(violated(s).contains(Invariant::kTransferLog));
}

TEST(InvariantsTest, NegativeTotalsAreReportedWithoutOverflow) {
  LedgerState s = consistent_state();
  s.accounts[kAlice].debits = std::numeric_limits<Amount>::min();
  s.accounts[kAlice].credits = std::numeric_limits<Amount>::max();
  // Must not crash or trip UBSan, and must report the corruption.
  EXPECT_TRUE(violated(s).contains(Invariant::kBalanceMatchesHistory));
}

TEST(InvariantsTest, ReportOrderIsDeterministic) {
  // Two states with the same contents but different hash-map insertion
  // histories must produce byte-identical reports (rule R7).
  LedgerState a = consistent_state();
  LedgerState b;
  b.transfers = a.transfers;
  b.last_timestamp = a.last_timestamp;
  std::vector<AccountId> ids;
  for (const auto& [id, account] : a.accounts) ids.push_back(id);
  std::sort(ids.rbegin(), ids.rend());
  for (AccountId id : ids) b.accounts.emplace(id, a.accounts.at(id));
  b.idempotency.reserve(1024);  // different bucket count
  for (const auto& [k, r] : a.idempotency) b.idempotency.emplace(k, r);

  for (LedgerState* s : {&a, &b}) {
    for (auto& [id, account] : s->accounts) account.credits += 7;  // corrupt every account
    for (auto& [k, r] : s->idempotency) r.result.replayed = true;  // and every record
  }
  const std::string report_a = format_violations(check_invariants(a));
  EXPECT_FALSE(report_a.empty());
  EXPECT_EQ(report_a, format_violations(check_invariants(b)));
}

}  // namespace
}  // namespace ledger
