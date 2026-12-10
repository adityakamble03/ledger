#include "core/ledger.h"

#include <gtest/gtest.h>

#include <limits>

#include "core/invariants.h"

namespace ledger {
namespace {

using currency::kEUR;
using currency::kUSD;

constexpr AccountId kBank = 1;  // funding source: allow_negative
constexpr AccountId kAlice = 2;
constexpr AccountId kBob = 3;
constexpr AccountId kMissing = 99;
constexpr Timestamp kNow = 1'000'000;
constexpr Amount kMax = std::numeric_limits<Amount>::max();

IdempotencyKey key(std::uint64_t n) { return IdempotencyKey{.hi = 0xC0FFEE, .lo = n}; }

TransferRequest xfer(std::uint64_t k, AccountId from, AccountId to, Amount amount,
                     Currency currency = kUSD) {
  return TransferRequest{.key = key(k),
                         .debit_account = from,
                         .credit_account = to,
                         .amount = amount,
                         .currency = currency};
}

class LedgerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(ledger_.create_account({.id = kBank, .currency = kUSD, .allow_negative = true}),
              Status::kOk);
    ASSERT_EQ(ledger_.create_account({.id = kAlice, .currency = kUSD}), Status::kOk);
    ASSERT_EQ(ledger_.create_account({.id = kBob, .currency = kUSD}), Status::kOk);
  }

  // Whatever a test does, it must leave the ledger consistent.
  void TearDown() override {
    const std::vector<Violation> violations = check_invariants(ledger_.state());
    EXPECT_TRUE(violations.empty()) << format_violations(violations);
  }

  Amount balance(AccountId id) const { return ledger_.find_account(id)->balance(); }

  TransferResult transfer(const TransferRequest& req) { return ledger_.transfer(req, kNow); }

  // Funds `id` from the bank using key `k`.
  void fund(AccountId id, Amount amount, std::uint64_t k) {
    ASSERT_EQ(transfer(xfer(k, kBank, id, amount)).status, Status::kOk);
  }

  Ledger ledger_;
};

// ---------------------------------------------------------------- accounts

TEST_F(LedgerTest, NewAccountStartsEmpty) {
  const std::optional<Account> a = ledger_.find_account(kAlice);
  ASSERT_TRUE(a.has_value());
  EXPECT_EQ(a->currency, kUSD);
  EXPECT_FALSE(a->allow_negative);
  EXPECT_EQ(a->debits, 0);
  EXPECT_EQ(a->credits, 0);
  EXPECT_EQ(a->balance(), 0);
  EXPECT_FALSE(ledger_.find_account(kMissing).has_value());
}

TEST_F(LedgerTest, CreateAccountRejectsInvalidSpecs) {
  EXPECT_EQ(ledger_.create_account({.id = 0, .currency = kUSD}), Status::kInvalidAccountId);
  EXPECT_EQ(ledger_.create_account({.id = 10, .currency = 0}), Status::kInvalidCurrency);
  EXPECT_EQ(ledger_.create_account({.id = 10, .currency = 1000}), Status::kInvalidCurrency);
  EXPECT_FALSE(ledger_.find_account(10).has_value());
}

TEST_F(LedgerTest, CreateAccountIsIdempotentById) {
  // A retried creation with identical fields is reported as kAccountExists...
  EXPECT_EQ(ledger_.create_account({.id = kAlice, .currency = kUSD}), Status::kAccountExists);
  // ...while the same id with different fields is a conflict.
  EXPECT_EQ(ledger_.create_account({.id = kAlice, .currency = kEUR}), Status::kAccountIdConflict);
  EXPECT_EQ(ledger_.create_account({.id = kAlice, .currency = kUSD, .allow_negative = true}),
            Status::kAccountIdConflict);
  // Neither changes the existing account.
  EXPECT_EQ(ledger_.find_account(kAlice)->currency, kUSD);
  EXPECT_FALSE(ledger_.find_account(kAlice)->allow_negative);
}

// --------------------------------------------------------------- transfers

TEST_F(LedgerTest, TransferMovesMoneyAndRecordsIt) {
  fund(kAlice, 100, 1);
  const TransferResult r = transfer(xfer(2, kAlice, kBob, 30));

  EXPECT_EQ(r, (TransferResult{.status = Status::kOk, .transfer_id = 2}));
  EXPECT_EQ(balance(kBank), -100);
  EXPECT_EQ(balance(kAlice), 70);
  EXPECT_EQ(balance(kBob), 30);
  EXPECT_EQ(ledger_.find_account(kAlice)->debits, 30);
  EXPECT_EQ(ledger_.find_account(kAlice)->credits, 100);

  const std::optional<Transfer> t = ledger_.find_transfer(2);
  ASSERT_TRUE(t.has_value());
  EXPECT_EQ(t->id, 2u);
  EXPECT_EQ(t->key, key(2));
  EXPECT_EQ(t->debit_account, kAlice);
  EXPECT_EQ(t->credit_account, kBob);
  EXPECT_EQ(t->amount, 30);
  EXPECT_EQ(t->currency, kUSD);
}

TEST_F(LedgerTest, FindTransferOutOfRange) {
  fund(kAlice, 1, 1);
  EXPECT_FALSE(ledger_.find_transfer(0).has_value());
  EXPECT_TRUE(ledger_.find_transfer(1).has_value());
  EXPECT_FALSE(ledger_.find_transfer(2).has_value());
}

TEST_F(LedgerTest, StatelessRejectionsAreNotRecorded) {
  const std::uint64_t k = 7;
  TransferRequest no_key = xfer(k, kBank, kAlice, 1);
  no_key.key = IdempotencyKey{};  // all-zero == missing
  EXPECT_EQ(transfer(no_key).status, Status::kMissingIdempotencyKey);
  EXPECT_EQ(transfer(xfer(k, 0, kAlice, 1)).status, Status::kInvalidAccountId);
  EXPECT_EQ(transfer(xfer(k, kBank, 0, 1)).status, Status::kInvalidAccountId);
  EXPECT_EQ(transfer(xfer(k, kAlice, kAlice, 1)).status, Status::kSameAccount);
  EXPECT_EQ(transfer(xfer(k, kBank, kAlice, 0)).status, Status::kInvalidAmount);
  EXPECT_EQ(transfer(xfer(k, kBank, kAlice, -5)).status, Status::kInvalidAmount);
  EXPECT_EQ(transfer(xfer(k, kBank, kAlice, 1, 0)).status, Status::kInvalidCurrency);
  EXPECT_TRUE(ledger_.state().idempotency.empty());
  EXPECT_TRUE(ledger_.state().transfers.empty());

  // Key 7 was never burned, so a valid request can still use it.
  EXPECT_EQ(transfer(xfer(k, kBank, kAlice, 1)).status, Status::kOk);
}

TEST_F(LedgerTest, InsufficientFundsChangesNothing) {
  fund(kAlice, 50, 1);
  const TransferResult r = transfer(xfer(2, kAlice, kBob, 51));
  EXPECT_EQ(r, (TransferResult{.status = Status::kInsufficientFunds}));
  EXPECT_EQ(balance(kAlice), 50);
  EXPECT_EQ(balance(kBob), 0);
  EXPECT_EQ(ledger_.state().transfers.size(), 1u);
}

TEST_F(LedgerTest, SpendingTheExactBalanceIsAllowed) {
  fund(kAlice, 50, 1);
  EXPECT_EQ(transfer(xfer(2, kAlice, kBob, 50)).status, Status::kOk);
  EXPECT_EQ(balance(kAlice), 0);
}

TEST_F(LedgerTest, AllowNegativeAccountsCanGoNegative) {
  fund(kAlice, 1'000'000, 1);
  EXPECT_EQ(balance(kBank), -1'000'000);
}

TEST_F(LedgerTest, MissingAccountIsRecorded) {
  EXPECT_EQ(transfer(xfer(1, kBank, kMissing, 5)).status, Status::kAccountNotFound);
  EXPECT_EQ(transfer(xfer(2, kMissing, kBank, 5)).status, Status::kAccountNotFound);
  EXPECT_EQ(ledger_.state().idempotency.size(), 2u);
}

TEST_F(LedgerTest, CurrencyMustMatchBothAccounts) {
  ASSERT_EQ(ledger_.create_account({.id = 10, .currency = kEUR}), Status::kOk);
  fund(kAlice, 100, 1);
  // Accounts in different currencies.
  EXPECT_EQ(transfer(xfer(2, kAlice, 10, 5, kUSD)).status, Status::kCurrencyMismatch);
  EXPECT_EQ(transfer(xfer(3, kAlice, 10, 5, kEUR)).status, Status::kCurrencyMismatch);
  // Both accounts in USD, but the request says EUR.
  EXPECT_EQ(transfer(xfer(4, kAlice, kBob, 5, kEUR)).status, Status::kCurrencyMismatch);
  EXPECT_EQ(balance(kAlice), 100);
}

TEST_F(LedgerTest, OverflowIsRejectedNotWrapped) {
  ASSERT_EQ(transfer(xfer(1, kBank, kAlice, kMax)).status, Status::kOk);
  EXPECT_EQ(balance(kAlice), kMax);
  // Alice's credits and the bank's debits are both at INT64_MAX.
  EXPECT_EQ(transfer(xfer(2, kBank, kAlice, 1)).status, Status::kOverflow);
  EXPECT_EQ(transfer(xfer(3, kBank, kBob, 1)).status, Status::kOverflow);
  EXPECT_EQ(balance(kAlice), kMax);
  EXPECT_EQ(balance(kBob), 0);
  // Money can still move out of the full account.
  EXPECT_EQ(transfer(xfer(4, kAlice, kBob, kMax)).status, Status::kOk);
  EXPECT_EQ(balance(kBob), kMax);
}

TEST_F(LedgerTest, FailedTransfersConsumeNoIdOrTimestamp) {
  EXPECT_EQ(transfer(xfer(1, kAlice, kBob, 1)).status, Status::kInsufficientFunds);
  EXPECT_EQ(transfer(xfer(2, kBank, kAlice, 1)).transfer_id, 1u);
  EXPECT_EQ(ledger_.find_transfer(1)->timestamp, kNow);
}

// ------------------------------------------------------------- idempotency

TEST_F(LedgerTest, RetryReturnsOriginalResultWithOneEffect) {
  fund(kAlice, 100, 1);
  const TransferRequest req = xfer(2, kAlice, kBob, 30);
  const TransferResult first = transfer(req);
  ASSERT_EQ(first.status, Status::kOk);
  EXPECT_FALSE(first.replayed);

  for (int i = 0; i < 100; ++i) {
    const TransferResult retry = ledger_.transfer(req, kNow + i);
    EXPECT_EQ(retry.status, first.status);
    EXPECT_EQ(retry.transfer_id, first.transfer_id);
    EXPECT_TRUE(retry.replayed);
  }
  EXPECT_EQ(balance(kAlice), 70);
  EXPECT_EQ(balance(kBob), 30);
  EXPECT_EQ(ledger_.state().transfers.size(), 2u);
}

TEST_F(LedgerTest, RetryOfFailedTransferReturnsOriginalFailure) {
  const TransferRequest req = xfer(1, kAlice, kBob, 30);
  EXPECT_EQ(transfer(req).status, Status::kInsufficientFunds);

  fund(kAlice, 100, 2);
  // Alice can now afford it, but the key already has a recorded outcome.
  const TransferResult retry = transfer(req);
  EXPECT_EQ(retry, (TransferResult{.status = Status::kInsufficientFunds, .replayed = true}));
  EXPECT_EQ(balance(kAlice), 100);

  // To try again, the client uses a new key.
  EXPECT_EQ(transfer(xfer(3, kAlice, kBob, 30)).status, Status::kOk);
}

TEST_F(LedgerTest, KeyReuseWithDifferentParametersIsRejected) {
  fund(kAlice, 100, 1);
  ASSERT_EQ(transfer(xfer(2, kAlice, kBob, 30)).status, Status::kOk);

  EXPECT_EQ(transfer(xfer(2, kAlice, kBob, 31)).status, Status::kIdempotencyKeyReused);
  EXPECT_EQ(transfer(xfer(2, kBob, kAlice, 30)).status, Status::kIdempotencyKeyReused);
  EXPECT_EQ(transfer(xfer(2, kBank, kBob, 30)).status, Status::kIdempotencyKeyReused);
  EXPECT_EQ(balance(kAlice), 70);
  EXPECT_EQ(balance(kBob), 30);

  // The original request still replays its original result.
  EXPECT_EQ(transfer(xfer(2, kAlice, kBob, 30)),
            (TransferResult{.status = Status::kOk, .transfer_id = 2, .replayed = true}));
}

TEST_F(LedgerTest, KeyReuseRejectedEvenWhenOriginalFailed) {
  EXPECT_EQ(transfer(xfer(1, kBank, kMissing, 5)).status, Status::kAccountNotFound);
  // Reusing the failed key for a different request is still misuse.
  EXPECT_EQ(transfer(xfer(1, kBank, kAlice, 5)).status, Status::kIdempotencyKeyReused);
  EXPECT_EQ(balance(kAlice), 0);
}

// -------------------------------------------------------------- timestamps

TEST_F(LedgerTest, TimestampsFollowTheClockWhenItMovesForward) {
  ASSERT_EQ(ledger_.transfer(xfer(1, kBank, kAlice, 1), 5'000).status, Status::kOk);
  ASSERT_EQ(ledger_.transfer(xfer(2, kBank, kAlice, 1), 9'000).status, Status::kOk);
  EXPECT_EQ(ledger_.find_transfer(1)->timestamp, 5'000);
  EXPECT_EQ(ledger_.find_transfer(2)->timestamp, 9'000);
}

TEST_F(LedgerTest, TimestampsStayStrictlyIncreasingWhenTheClockGoesBackwards) {
  ASSERT_EQ(ledger_.transfer(xfer(1, kBank, kAlice, 1), 5'000).status, Status::kOk);
  ASSERT_EQ(ledger_.transfer(xfer(2, kBank, kAlice, 1), 1'000).status, Status::kOk);  // jump back
  ASSERT_EQ(ledger_.transfer(xfer(3, kBank, kAlice, 1), 5'000).status, Status::kOk);  // same reading
  EXPECT_EQ(ledger_.find_transfer(1)->timestamp, 5'000);
  EXPECT_EQ(ledger_.find_transfer(2)->timestamp, 5'001);
  EXPECT_EQ(ledger_.find_transfer(3)->timestamp, 5'002);
  EXPECT_EQ(ledger_.state().last_timestamp, 5'002);
}

}  // namespace
}  // namespace ledger
