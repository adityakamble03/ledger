// The checker is the simulator's oracle: a check that never fires proves
// nothing. Each test feeds it a specific violation and expects it to fire,
// and feeds it the nearest legitimate behaviour and expects silence.
#include "simulator/checker.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "env/random.h"
#include "sim/sim_disk.h"

namespace ledger::simulator {
namespace {

using server::Reply;
using server::ReplyKind;
using storage::DurableLedger;

const TransferRequest kPay{.key = {.hi = 2, .lo = 1}, .debit_account = 1, .credit_account = 2, .amount = 10,
                           .currency = currency::kUSD};
const AccountSpec kFunding{.id = 1, .currency = currency::kUSD, .allow_negative = true};
const AccountSpec kAccount{.id = 2, .currency = currency::kUSD, .allow_negative = false};

Reply transfer_reply(std::uint64_t op, Status status, TransferId id, bool replayed = false) {
  return Reply{.op_id = op, .attempt = 1, .kind = ReplyKind::kTransfer, .status = status, .transfer_id = id,
               .replayed = replayed};
}
Reply create_reply(std::uint64_t op, Status status) {
  return Reply{.op_id = op, .attempt = 1, .kind = ReplyKind::kCreateAccount, .status = status};
}

class CheckerTest : public ::testing::Test {
 protected:
  // A durable ledger whose log the checker observes, as in a simulation run.
  std::unique_ptr<DurableLedger> open_observed(sim::SimDisk& disk) {
    DurableLedger::OpenResult r = DurableLedger::open(disk);
    EXPECT_EQ(r.status, storage::StoreStatus::kOk);
    r.ledger->set_observer(&checker_);
    return std::move(r.ledger);
  }

  Checker checker_;
  Xoshiro256 rng_{1};
  sim::SimDisk disk_{rng_};
};

TEST_F(CheckerTest, C1_DifferentRepliesToTheSameRequestAreCaught) {
  checker_.on_operation(2, 1, kPay);
  checker_.on_operation(3, 1, kPay);  // another client sends the very same request
  checker_.on_reply_sent(2, transfer_reply(1, Status::kOk, 5));
  EXPECT_FALSE(checker_.failed());
  checker_.on_reply_sent(3, transfer_reply(1, Status::kOk, 6));
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "C1");
}

TEST_F(CheckerTest, C1_OnlyTheReplayedFlagMayDiffer) {
  checker_.on_operation(2, 1, kPay);
  checker_.on_reply_sent(2, transfer_reply(1, Status::kInsufficientFunds, 0));
  checker_.on_reply_sent(2, transfer_reply(1, Status::kInsufficientFunds, 0, /*replayed=*/true));
  EXPECT_FALSE(checker_.failed());
}

// The replayed flag is part of the API (Stripe's Idempotent-Replayed header):
// an effect is executed once, so only one reply may say it was not a replay.
TEST_F(CheckerTest, C1_TwoRepliesClaimingTheFirstExecutionAreCaught) {
  checker_.on_operation(2, 1, kPay);
  checker_.on_reply_sent(2, transfer_reply(1, Status::kOk, 5));
  checker_.on_reply_sent(2, transfer_reply(1, Status::kOk, 5, /*replayed=*/true));
  EXPECT_FALSE(checker_.failed());
  checker_.on_reply_sent(2, transfer_reply(1, Status::kOk, 5, /*replayed=*/false));
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "C1");
}

TEST_F(CheckerTest, C1_RejectionsAreNeverReplaysAndMayRepeat) {
  TransferRequest invalid = kPay;
  invalid.amount = 0;
  checker_.on_operation(2, 1, invalid);
  checker_.on_reply_sent(2, transfer_reply(1, Status::kInvalidAmount, 0));
  checker_.on_reply_sent(2, transfer_reply(1, Status::kInvalidAmount, 0));
  EXPECT_FALSE(checker_.failed());
}

TEST_F(CheckerTest, C1_ADifferentRequestUnderTheSameKeyIsADifferentRequest) {
  TransferRequest other = kPay;
  other.amount = 11;
  checker_.on_operation(2, 1, kPay);
  checker_.on_operation(2, 2, other);
  checker_.on_reply_sent(2, transfer_reply(1, Status::kOk, 1));
  checker_.on_reply_sent(2, transfer_reply(2, Status::kIdempotencyKeyReused, 0));
  EXPECT_FALSE(checker_.failed());
}

TEST_F(CheckerTest, C1_AccountCreationRepliesMustAgree) {
  checker_.on_operation(2, 1, kAccount);
  checker_.on_reply_sent(2, create_reply(1, Status::kOk));
  checker_.on_reply_sent(2, create_reply(1, Status::kAccountExists));  // a retry: same answer
  EXPECT_FALSE(checker_.failed());
  checker_.on_reply_sent(2, create_reply(1, Status::kAccountIdConflict));
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "C1");
}

TEST_F(CheckerTest, D1_AnAcknowledgedTransferMissingAfterRecoveryIsCaught) {
  std::unique_ptr<DurableLedger> store = open_observed(disk_);
  ASSERT_EQ(store->create_account(kFunding), Status::kOk);
  ASSERT_EQ(store->create_account(kAccount), Status::kOk);
  ASSERT_EQ(store->commit(), storage::StoreStatus::kOk);
  checker_.on_recovered(*store);
  EXPECT_FALSE(checker_.failed());

  // The server claims the transfer succeeded, but it never reached the log.
  checker_.on_operation(2, 1, kPay);
  checker_.on_reply_sent(2, transfer_reply(1, Status::kOk, 1));
  checker_.on_recovered(*store);
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "D1");
}

TEST_F(CheckerTest, D1_AnAcknowledgedTransferThatSurvivesPasses) {
  std::unique_ptr<DurableLedger> store = open_observed(disk_);
  ASSERT_EQ(store->create_account(kFunding), Status::kOk);
  ASSERT_EQ(store->create_account(kAccount), Status::kOk);
  checker_.on_operation(2, 1, kPay);
  const TransferResult result = store->transfer(kPay, 1'000);
  ASSERT_EQ(store->commit(), storage::StoreStatus::kOk);
  checker_.on_reply_sent(2, transfer_reply(1, result.status, result.transfer_id));
  checker_.on_recovered(*store);
  EXPECT_FALSE(checker_.failed()) << checker_.failure()->detail;
  EXPECT_EQ(checker_.stats().effects_verified, 1u);
}

TEST_F(CheckerTest, D2_ARecoveredStateThatIsNotALogPrefixIsCaught) {
  std::unique_ptr<DurableLedger> store = open_observed(disk_);
  ASSERT_EQ(store->create_account(kFunding), Status::kOk);
  ASSERT_EQ(store->create_account(kAccount), Status::kOk);

  // A different disk holding a different second command, with the same LSNs.
  Xoshiro256 other_rng(2);
  sim::SimDisk other_disk(other_rng);
  DurableLedger::OpenResult other = DurableLedger::open(other_disk);
  ASSERT_EQ(other.ledger->create_account(kFunding), Status::kOk);
  ASSERT_EQ(other.ledger->create_account(AccountSpec{.id = 3, .currency = currency::kUSD}), Status::kOk);
  checker_.on_recovered(*other.ledger);
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "D2");
}

TEST_F(CheckerTest, D2_RecoveringToAnEarlierPointThanBeforeIsCaught) {
  std::unique_ptr<DurableLedger> store = open_observed(disk_);
  ASSERT_EQ(store->create_account(kFunding), Status::kOk);
  ASSERT_EQ(store->create_account(kAccount), Status::kOk);
  checker_.on_recovered(*store);  // lsn 2
  EXPECT_FALSE(checker_.failed());

  Xoshiro256 other_rng(2);
  sim::SimDisk other_disk(other_rng);
  DurableLedger::OpenResult other = DurableLedger::open(other_disk);
  ASSERT_EQ(other.ledger->create_account(kFunding), Status::kOk);
  checker_.on_recovered(*other.ledger);  // lsn 1 < 2
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "D2");
}

TEST_F(CheckerTest, D2_AGapInTheLogIsCaught) {
  checker_.on_logged(1, storage::CreateAccountCommand{.spec = kFunding});
  checker_.on_logged(3, storage::CreateAccountCommand{.spec = kAccount});
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "D2");
}

TEST_F(CheckerTest, AuditReportsTheViolatedInvariant) {
  LedgerState state;
  state.accounts[1] = Account{.id = 1, .currency = currency::kUSD, .allow_negative = false, .debits = 0, .credits = 5};
  checker_.audit(state);  // money from nowhere: breaks I2 (reported first) and I1
  ASSERT_TRUE(checker_.failed());
  EXPECT_EQ(checker_.failure()->invariant, "I2");
  EXPECT_NE(checker_.failure()->detail.find("I1 conservation"), std::string::npos);
}

TEST_F(CheckerTest, TheFirstFailureIsKept) {
  checker_.fail("D1", "first");
  checker_.fail("C1", "second");
  EXPECT_EQ(checker_.failure()->invariant, "D1");
  EXPECT_EQ(checker_.failure()->detail, "first");
}

}  // namespace
}  // namespace ledger::simulator
