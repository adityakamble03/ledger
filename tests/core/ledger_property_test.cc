// Randomized differential test: the ledger against a reference model.
//
// A seeded stream of operations is fed to both the Ledger and a deliberately
// naive ReferenceModel. The stream includes valid transfers, invalid ones,
// retries, key reuse with changed parameters, amounts near INT64_MAX, account
// creation (including duplicates), and a wall clock that often jumps
// backwards. After EVERY step:
//   1. the ledger's result equals the model's prediction exactly;
//   2. every account and the newest transfer equal the model's;
//   3. check_invariants() reports nothing.
//
// Checks 1 and 2 catch a ledger that rejects valid work or does the wrong
// thing. Check 3 catches inconsistent internal state. Safety invariants alone
// would accept a ledger that rejects everything (DESIGN.md §5.3).
//
// A failure prints its seed. To replay a single seed:
//   LEDGER_SEED=<seed> ./ledger_tests --gtest_filter='LedgerProperty.*'
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/invariants.h"
#include "core/ledger.h"
#include "env/random.h"

namespace ledger {
namespace {

constexpr Amount kMax = std::numeric_limits<Amount>::max();

// A direct transcription of DESIGN.md §4.1, using ordered maps and sharing no
// code with Ledger. Slow and obvious on purpose.
class ReferenceModel {
 public:
  struct Acct {
    Currency currency = 0;
    bool allow_negative = false;
    Amount debits = 0;
    Amount credits = 0;
  };

  Status create_account(const AccountSpec& spec) {
    using enum Status;
    if (spec.id == 0) return kInvalidAccountId;
    if (spec.currency < 1 || spec.currency > 999) return kInvalidCurrency;
    if (auto it = accounts_.find(spec.id); it != accounts_.end()) {
      const bool same = it->second.currency == spec.currency &&
                        it->second.allow_negative == spec.allow_negative;
      return same ? kAccountExists : kAccountIdConflict;
    }
    accounts_[spec.id] = Acct{.currency = spec.currency, .allow_negative = spec.allow_negative};
    return kOk;
  }

  TransferResult transfer(const TransferRequest& r, Timestamp now) {
    using enum Status;
    if (r.key.hi == 0 && r.key.lo == 0) return {kMissingIdempotencyKey};
    if (r.debit_account == 0 || r.credit_account == 0) return {kInvalidAccountId};
    if (r.debit_account == r.credit_account) return {kSameAccount};
    if (r.amount <= 0) return {kInvalidAmount};
    if (r.currency < 1 || r.currency > 999) return {kInvalidCurrency};

    if (auto it = seen_.find(r.key); it != seen_.end()) {
      if (!(it->second.first == r)) return {kIdempotencyKeyReused};
      TransferResult replay = it->second.second;
      replay.replayed = true;
      return replay;
    }
    const TransferResult result = execute(r, now);
    seen_[r.key] = {r, result};
    return result;
  }

  const std::map<AccountId, Acct>& accounts() const { return accounts_; }
  const std::vector<Transfer>& transfers() const { return transfers_; }

 private:
  TransferResult execute(const TransferRequest& r, Timestamp now) {
    using enum Status;
    auto d = accounts_.find(r.debit_account);
    auto c = accounts_.find(r.credit_account);
    if (d == accounts_.end() || c == accounts_.end()) return {kAccountNotFound};
    Acct& from = d->second;
    Acct& to = c->second;
    if (from.currency != r.currency || to.currency != r.currency) return {kCurrencyMismatch};
    if (!from.allow_negative && from.credits - from.debits < r.amount) return {kInsufficientFunds};
    if (from.debits > kMax - r.amount || to.credits > kMax - r.amount) return {kOverflow};

    from.debits += r.amount;
    to.credits += r.amount;
    last_timestamp_ = std::max(now, last_timestamp_ + 1);
    const TransferId id = transfers_.size() + 1;
    transfers_.push_back(Transfer{.id = id,
                                  .key = r.key,
                                  .debit_account = r.debit_account,
                                  .credit_account = r.credit_account,
                                  .amount = r.amount,
                                  .currency = r.currency,
                                  .timestamp = last_timestamp_});
    return {kOk, id};
  }

  std::map<AccountId, Acct> accounts_;
  std::map<IdempotencyKey, std::pair<TransferRequest, TransferResult>> seen_;
  std::vector<Transfer> transfers_;
  Timestamp last_timestamp_ = 0;
};

// Account ids 1..12. 1 (USD) and 2 (EUR) are funding sources created up
// front; 3..8 are created up front with a random currency; 9..12 appear only
// if the random stream creates them, so kAccountNotFound occurs naturally.
constexpr AccountId kUsdSource = 1;
constexpr AccountId kEurSource = 2;
constexpr std::int64_t kMaxAccountId = 12;
constexpr AccountSpec kFundingSources[] = {
    {.id = kUsdSource, .currency = currency::kUSD, .allow_negative = true},
    {.id = kEurSource, .currency = currency::kEUR, .allow_negative = true},
};

// Generates the operation stream. All randomness comes from `rng`.
class Workload {
 public:
  explicit Workload(Random& rng) : rng_(rng) {}

  Currency currency() {
    if (rng_.chance(1, 50)) return 0;  // invalid
    return rng_.chance(1, 2) ? currency::kUSD : currency::kEUR;
  }

  AccountId account() {
    if (rng_.chance(1, 40)) return 0;  // invalid
    return static_cast<AccountId>(rng_.range(1, kMaxAccountId));
  }

  AccountSpec account_spec() {
    return AccountSpec{.id = account(), .currency = currency(), .allow_negative = rng_.chance(1, 5)};
  }

  Amount amount() {
    switch (rng_.uniform(20)) {
      case 0: return rng_.range(-3, 0);                   // invalid
      case 1: return kMax - rng_.range(0, 3);             // overflow territory
      case 2: case 3: return rng_.range(1'000, 1'000'000);
      default: return rng_.range(1, 500);
    }
  }

  TransferRequest transfer() {
    // A quarter of requests resend an earlier one: a retry or, a third of the
    // time, key reuse with a changed amount.
    if (!sent_.empty() && rng_.chance(1, 4)) {
      TransferRequest r = sent_[static_cast<std::size_t>(rng_.uniform(sent_.size()))];
      if (rng_.chance(1, 3)) r.amount = (r.amount == kMax) ? r.amount - 1 : r.amount + 1;
      return r;
    }
    TransferRequest r;
    r.key = rng_.chance(1, 50) ? IdempotencyKey{} : IdempotencyKey{.hi = 1, .lo = next_key_++};
    // Debit a funding source a third of the time, so plenty of transfers succeed.
    if (rng_.chance(1, 3)) {
      const bool usd = rng_.chance(1, 2);
      r.debit_account = usd ? kUsdSource : kEurSource;
      r.currency = usd ? currency::kUSD : currency::kEUR;
    } else {
      r.debit_account = account();
      r.currency = currency();
    }
    r.credit_account = account();
    r.amount = amount();
    sent_.push_back(r);
    return r;
  }

 private:
  Random& rng_;
  std::vector<TransferRequest> sent_;
  std::uint64_t next_key_ = 1;
};

void expect_same_state(const Ledger& ledger, const ReferenceModel& model) {
  ASSERT_EQ(ledger.state().accounts.size(), model.accounts().size());
  for (const auto& [id, want] : model.accounts()) {
    const std::optional<Account> got = ledger.find_account(id);
    ASSERT_TRUE(got.has_value()) << "account " << id;
    ASSERT_EQ(got->currency, want.currency) << "account " << id;
    ASSERT_EQ(got->allow_negative, want.allow_negative) << "account " << id;
    ASSERT_EQ(got->debits, want.debits) << "account " << id;
    ASSERT_EQ(got->credits, want.credits) << "account " << id;
  }
  ASSERT_EQ(ledger.state().transfers.size(), model.transfers().size());
  if (!model.transfers().empty()) {
    ASSERT_TRUE(ledger.state().transfers.back() == model.transfers().back());
  }
}

void run_seed(std::uint64_t seed, int steps) {
  SCOPED_TRACE(testing::Message() << "seed=" << seed << "  (replay: LEDGER_SEED=" << seed << ")");
  Xoshiro256 rng(seed);
  Workload workload(rng);
  Ledger ledger;
  ReferenceModel model;

  for (const AccountSpec& spec : kFundingSources) {
    ASSERT_EQ(ledger.create_account(spec), model.create_account(spec));
  }
  for (AccountId id = 3; id <= 8; ++id) {
    const AccountSpec spec{.id = id, .currency = rng.chance(1, 2) ? currency::kUSD : currency::kEUR};
    ASSERT_EQ(ledger.create_account(spec), model.create_account(spec));
  }

  Timestamp now = 1'000'000'000;
  for (int step = 0; step < steps; ++step) {
    SCOPED_TRACE(testing::Message() << "step=" << step);
    now += rng.range(-2'000, 5'000);  // the wall clock goes backwards ~29% of the time

    if (rng.chance(1, 20)) {
      const AccountSpec spec = workload.account_spec();
      ASSERT_EQ(ledger.create_account(spec), model.create_account(spec));
    } else {
      const TransferRequest req = workload.transfer();
      const TransferResult want = model.transfer(req, now);
      const TransferResult got = ledger.transfer(req, now);
      ASSERT_EQ(got, want);
    }

    expect_same_state(ledger, model);
    if (testing::Test::HasFatalFailure()) return;

    const std::vector<Violation> violations = check_invariants(ledger.state());
    ASSERT_TRUE(violations.empty()) << format_violations(violations);
  }
}

TEST(LedgerProperty, MatchesReferenceModelAndKeepsInvariants) {
  constexpr std::uint64_t kSeeds = 200;
  constexpr int kSteps = 400;

  if (const char* env = std::getenv("LEDGER_SEED")) {
    run_seed(std::strtoull(env, nullptr, 10), kSteps);
    return;
  }
  for (std::uint64_t seed = 1; seed <= kSeeds; ++seed) {
    run_seed(seed, kSteps);
    if (HasFailure()) return;  // stop at the first failing seed
  }
}

// The test is useless if the stream never reaches the interesting outcomes.
// Count each status over the default seeds and require all of them to appear.
TEST(LedgerProperty, WorkloadReachesEveryTransferOutcome) {
  std::map<Status, int> executed;  // first-time results, by status
  int replayed = 0;
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    Xoshiro256 rng(seed);
    Workload workload(rng);
    Ledger ledger;
    for (const AccountSpec& spec : kFundingSources) {
      ASSERT_EQ(ledger.create_account(spec), Status::kOk);
    }
    for (AccountId id = 3; id <= 8; ++id) {
      ASSERT_EQ(ledger.create_account({.id = id, .currency = currency::kUSD}), Status::kOk);
    }
    for (int step = 0; step < 400; ++step) {
      const TransferResult r = ledger.transfer(workload.transfer(), step);
      if (r.replayed) {
        ++replayed;
      } else {
        ++executed[r.status];
      }
    }
  }
  for (Status s : {Status::kOk, Status::kMissingIdempotencyKey, Status::kInvalidAccountId,
                   Status::kSameAccount, Status::kInvalidAmount, Status::kInvalidCurrency,
                   Status::kIdempotencyKeyReused, Status::kAccountNotFound,
                   Status::kCurrencyMismatch, Status::kInsufficientFunds, Status::kOverflow}) {
    EXPECT_GT(executed[s], 0) << "workload never produced " << s;
  }
  EXPECT_GT(replayed, 0) << "workload never produced a replayed result";
}

}  // namespace
}  // namespace ledger
