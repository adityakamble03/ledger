#include "core/ledger.h"

#include <algorithm>
#include <limits>

#include "common/assert.h"
#include "common/planted_bugs.h"

namespace ledger {
namespace {

// Is `b` the request stored under its key? Planted bug B5 (DESIGN.md §8.1)
// compares every field but the currency, the way a hand-written comparison or
// a request fingerprint does once a field is added and the comparison is not
// updated.
bool same_request(const TransferRequest& a, const TransferRequest& b) {
  if (LEDGER_PLANTED(kKeyReuseIgnoresCurrency)) {
    return a.key == b.key && a.debit_account == b.debit_account && a.credit_account == b.credit_account &&
           a.amount == b.amount;
  }
  return a == b;
}

constexpr Amount kMaxAmount = std::numeric_limits<Amount>::max();

// Both arguments are non-negative here, so this cannot itself overflow.
bool add_overflows(Amount total, Amount amount) { return total > kMaxAmount - amount; }

}  // namespace

Status Ledger::create_account(const AccountSpec& spec) noexcept {
  if (spec.id == 0) return Status::kInvalidAccountId;
  if (!is_valid_currency(spec.currency)) return Status::kInvalidCurrency;

  if (auto it = state_.accounts.find(spec.id); it != state_.accounts.end()) {
    const Account& existing = it->second;
    const bool same = existing.currency == spec.currency &&
                      existing.allow_negative == spec.allow_negative;
    return same ? Status::kAccountExists : Status::kAccountIdConflict;
  }

  state_.accounts.emplace(spec.id, Account{.id = spec.id,
                                           .currency = spec.currency,
                                           .allow_negative = spec.allow_negative});
  return Status::kOk;
}

TransferResult Ledger::transfer(const TransferRequest& req, Timestamp now) noexcept {
  // Steps 1-5: depend only on the request; never recorded.
  if (const Status s = validate(req); s != Status::kOk) return TransferResult{.status = s};

  // Step 6: idempotency.
  if (auto it = state_.idempotency.find(req.key); it != state_.idempotency.end()) {
    const IdempotencyRecord& record = it->second;
    if (!same_request(record.request, req)) return TransferResult{.status = Status::kIdempotencyKeyReused};
    TransferResult replay = record.result;
    replay.replayed = true;
    return replay;
  }

  // Steps 7-11: depend on state; the first outcome is recorded.
  const TransferResult result = execute(req, now);
  LEDGER_ASSERT(is_recorded_outcome(result.status));
  state_.idempotency.emplace(req.key, IdempotencyRecord{.request = req, .result = result});
  return result;
}

Status Ledger::validate(const TransferRequest& req) {
  if (req.key.is_zero()) return Status::kMissingIdempotencyKey;
  if (req.debit_account == 0 || req.credit_account == 0) return Status::kInvalidAccountId;
  if (req.debit_account == req.credit_account) return Status::kSameAccount;
  if (req.amount <= 0) return Status::kInvalidAmount;
  if (!is_valid_currency(req.currency)) return Status::kInvalidCurrency;
  return Status::kOk;
}

TransferResult Ledger::execute(const TransferRequest& req, Timestamp now) {
  auto debit_it = state_.accounts.find(req.debit_account);
  auto credit_it = state_.accounts.find(req.credit_account);
  if (debit_it == state_.accounts.end() || credit_it == state_.accounts.end()) {
    return TransferResult{.status = Status::kAccountNotFound};
  }
  Account& debit = debit_it->second;
  Account& credit = credit_it->second;

  if (debit.currency != req.currency || credit.currency != req.currency) {
    return TransferResult{.status = Status::kCurrencyMismatch};
  }
  if (!debit.allow_negative && debit.balance() < req.amount) {
    return TransferResult{.status = Status::kInsufficientFunds};
  }
  if (add_overflows(debit.debits, req.amount) || add_overflows(credit.credits, req.amount)) {
    return TransferResult{.status = Status::kOverflow};
  }

  // Every check has passed and nothing below can fail, so the update is
  // all-or-nothing (allocation failure terminates; see transfer()).
  LEDGER_ASSERT(state_.last_timestamp < std::numeric_limits<Timestamp>::max());
  const Timestamp timestamp = std::max(now, state_.last_timestamp + 1);
  const TransferId id = state_.transfers.size() + 1;

  debit.debits += req.amount;
  credit.credits += req.amount;
  state_.transfers.push_back(Transfer{.id = id,
                                      .key = req.key,
                                      .debit_account = req.debit_account,
                                      .credit_account = req.credit_account,
                                      .amount = req.amount,
                                      .currency = req.currency,
                                      .timestamp = timestamp});
  state_.last_timestamp = timestamp;

  LEDGER_ASSERT(debit.allow_negative || debit.balance() >= 0);
  return TransferResult{.status = Status::kOk, .transfer_id = id};
}

std::optional<Account> Ledger::find_account(AccountId id) const {
  auto it = state_.accounts.find(id);
  if (it == state_.accounts.end()) return std::nullopt;
  return it->second;
}

std::optional<Transfer> Ledger::find_transfer(TransferId id) const {
  if (id == 0 || id > state_.transfers.size()) return std::nullopt;
  return state_.transfers[static_cast<std::size_t>(id - 1)];
}

}  // namespace ledger
