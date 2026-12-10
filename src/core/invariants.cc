#include "core/invariants.h"

#include <algorithm>
#include <map>
#include <unordered_map>
#include <utility>

namespace ledger {
namespace {

// Unsigned 128-bit accumulator. A sum of up to 2^64 values each below 2^63
// cannot overflow it, so the checker's own arithmetic cannot hide a violation.
struct U128 {
  std::uint64_t hi = 0;
  std::uint64_t lo = 0;

  void add(std::uint64_t x) {
    lo += x;
    if (lo < x) ++hi;  // carry
  }
  friend bool operator==(const U128&, const U128&) = default;
};

U128 as_u128(Amount non_negative) {
  U128 r;
  r.add(static_cast<std::uint64_t>(non_negative));
  return r;
}

std::string format_u128(const U128& v) {
  if (v.hi == 0) return std::to_string(v.lo);
  return std::to_string(v.hi) + "*2^64+" + std::to_string(v.lo);
}

struct Totals {
  U128 debits;
  U128 credits;
};

}  // namespace

const char* to_string(Invariant inv) {
  switch (inv) {
    case Invariant::kConservation: return "I1 conservation";
    case Invariant::kBalanceMatchesHistory: return "I2 balance-matches-history";
    case Invariant::kNonNegativeBalance: return "I3 non-negative-balance";
    case Invariant::kIdempotency: return "I4 idempotency";
    case Invariant::kTransferLog: return "I5 transfer-log";
  }
  return "<unknown Invariant>";
}

std::vector<Violation> check_invariants(const LedgerState& s) {
  std::vector<Violation> out;
  auto fail = [&out](Invariant inv, std::string detail) {
    out.push_back(Violation{inv, std::move(detail)});
  };

  // This runs after every simulation step, so message strings are built only
  // when something is actually wrong (hence the `where` lambdas).

  // ---- I5: the transfer log is well-formed. While walking it, recompute every
  // account's totals from history for I2.
  std::unordered_map<AccountId, Totals> history;
  for (std::size_t i = 0; i < s.transfers.size(); ++i) {
    const Transfer& t = s.transfers[i];
    auto where = [i] { return "transfer at position " + std::to_string(i + 1); };

    if (t.id != i + 1) {
      fail(Invariant::kTransferLog,
           where() + " has id " + std::to_string(t.id) + "; ids must be dense 1..n");
    }
    if (i > 0 && t.timestamp <= s.transfers[i - 1].timestamp) {
      fail(Invariant::kTransferLog, where() + " has timestamp " + std::to_string(t.timestamp) +
                                        ", not after the previous " +
                                        std::to_string(s.transfers[i - 1].timestamp));
    }
    if (t.amount <= 0) {
      fail(Invariant::kTransferLog,
           where() + " has non-positive amount " + std::to_string(t.amount));
    }
    if (t.debit_account == t.credit_account) {
      fail(Invariant::kTransferLog, where() + " debits and credits the same account");
    }
    const auto debit = s.accounts.find(t.debit_account);
    const auto credit = s.accounts.find(t.credit_account);
    if (debit == s.accounts.end() || credit == s.accounts.end()) {
      fail(Invariant::kTransferLog, where() + " references a missing account");
    } else if (debit->second.currency != t.currency || credit->second.currency != t.currency) {
      fail(Invariant::kTransferLog, where() + " has currency " + std::to_string(t.currency) +
                                        " but its accounts do not");
    }
    if (t.amount > 0) {
      history[t.debit_account].debits.add(static_cast<std::uint64_t>(t.amount));
      history[t.credit_account].credits.add(static_cast<std::uint64_t>(t.amount));
    }
  }
  const Timestamp latest = s.transfers.empty() ? 0 : s.transfers.back().timestamp;
  if (s.last_timestamp != latest) {
    fail(Invariant::kTransferLog, "last_timestamp is " + std::to_string(s.last_timestamp) +
                                      " but the latest transfer has " + std::to_string(latest));
  }

  // ---- I2, I3 per account, and the per-currency sums for I1. Accounts are
  // visited in id order so the report is deterministic (rule R7).
  std::vector<const Account*> accounts;
  accounts.reserve(s.accounts.size());
  for (const auto& entry : s.accounts) accounts.push_back(&entry.second);
  std::sort(accounts.begin(), accounts.end(),
            [](const Account* a, const Account* b) { return a->id < b->id; });

  std::map<Currency, Totals> by_currency;  // ordered, for a deterministic report
  for (const Account* a : accounts) {
    auto who = [a] { return "account " + std::to_string(a->id); };
    Totals expected;  // zero if no transfer names this account
    if (auto it = history.find(a->id); it != history.end()) expected = it->second;

    const bool totals_valid = a->debits >= 0 && a->credits >= 0;
    if (!totals_valid || as_u128(a->debits) != expected.debits ||
        as_u128(a->credits) != expected.credits) {
      fail(Invariant::kBalanceMatchesHistory,
           who() + " has debits=" + std::to_string(a->debits) + " credits=" +
               std::to_string(a->credits) + " but its transfers sum to debits=" +
               format_u128(expected.debits) + " credits=" + format_u128(expected.credits));
    }
    if (!a->allow_negative && a->credits < a->debits) {
      // Report the totals, not credits - debits: on corrupted input that
      // subtraction could overflow.
      fail(Invariant::kNonNegativeBalance,
           who() + " does not allow a negative balance but has credits=" +
               std::to_string(a->credits) + " < debits=" + std::to_string(a->debits));
    }
    if (totals_valid) {  // invalid totals are already reported under I2
      Totals& c = by_currency[a->currency];
      c.debits.add(static_cast<std::uint64_t>(a->debits));
      c.credits.add(static_cast<std::uint64_t>(a->credits));
    }
  }
  for (const auto& [currency, totals] : by_currency) {
    if (totals.debits != totals.credits) {
      fail(Invariant::kConservation,
           "currency " + std::to_string(currency) + ": money created or destroyed, credits total " +
               format_u128(totals.credits) + " != debits total " + format_u128(totals.debits));
    }
  }

  // ---- I4, direction 1: every transfer is the effect recorded under its key.
  // If two transfers share a key, the record can point back to only one of
  // them, so the other is reported here.
  for (const Transfer& t : s.transfers) {
    auto where = [&t] { return "transfer " + std::to_string(t.id); };
    const auto it = s.idempotency.find(t.key);
    if (it == s.idempotency.end()) {
      fail(Invariant::kIdempotency,
           where() + " has no idempotency record for key " + to_string(t.key));
      continue;
    }
    const IdempotencyRecord& r = it->second;
    if (r.result.status != Status::kOk || r.result.transfer_id != t.id) {
      fail(Invariant::kIdempotency,
           where() + " is an effect of key " + to_string(t.key) + ", but that key's record says " +
               to_string(r.result.status) + " -> transfer " + std::to_string(r.result.transfer_id));
    }
    const TransferRequest& q = r.request;
    if (q.debit_account != t.debit_account || q.credit_account != t.credit_account ||
        q.amount != t.amount || q.currency != t.currency) {
      fail(Invariant::kIdempotency, where() + " differs from the request recorded under its key");
    }
  }

  // ---- I4, direction 2: every record is consistent. Visited in key order.
  std::vector<std::pair<IdempotencyKey, const IdempotencyRecord*>> records;
  records.reserve(s.idempotency.size());
  for (const auto& [key, record] : s.idempotency) records.emplace_back(key, &record);
  std::sort(records.begin(), records.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });

  for (const auto& entry : records) {
    const IdempotencyKey& key = entry.first;
    const IdempotencyRecord* r = entry.second;
    auto where = [&key] { return "idempotency record " + to_string(key); };
    if (r->request.key != key) {
      fail(Invariant::kIdempotency,
           where() + " stores a request for key " + to_string(r->request.key));
    }
    if (r->result.replayed) {
      fail(Invariant::kIdempotency, where() + " is stored with replayed=true");
    }
    if (!is_recorded_outcome(r->result.status)) {
      fail(Invariant::kIdempotency,
           where() + " stores " + to_string(r->result.status) + ", which must never be recorded");
    }
    const TransferId tid = r->result.transfer_id;
    if (r->result.status == Status::kOk) {
      if (tid == 0 || tid > s.transfers.size()) {
        fail(Invariant::kIdempotency,
             where() + " points to missing transfer " + std::to_string(tid));
      } else if (s.transfers[static_cast<std::size_t>(tid - 1)].key != key) {
        fail(Invariant::kIdempotency,
             where() + " points to transfer " + std::to_string(tid) + ", which has a different key");
      }
    } else if (tid != 0) {
      fail(Invariant::kIdempotency, where() + " failed with " + to_string(r->result.status) +
                                        " but points to transfer " + std::to_string(tid));
    }
  }

  return out;
}

std::string format_violations(const std::vector<Violation>& violations) {
  std::string out;
  for (const Violation& v : violations) {
    out += "  [";
    out += to_string(v.invariant);
    out += "] ";
    out += v.detail;
    out += '\n';
  }
  return out;
}

}  // namespace ledger
