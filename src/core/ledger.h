#pragma once

#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/types.h"

namespace ledger {

// The complete in-memory state of the ledger, as plain data. It is kept
// separate from Ledger so that the invariant checker (and later the snapshot
// writer) reads the state directly instead of trusting Ledger's bookkeeping,
// and so tests can build deliberately corrupted states.
//
// Hash maps are for lookup only: never let their iteration order reach any
// output (DESIGN.md §7.1, rule R7).
struct LedgerState {
  std::unordered_map<AccountId, Account> accounts;
  std::vector<Transfer> transfers;  // transfers[i].id == i + 1
  std::unordered_map<IdempotencyKey, IdempotencyRecord, IdempotencyKeyHash> idempotency;
  Timestamp last_timestamp = 0;  // timestamp of the latest transfer; 0 if there are none

  // Content equality (hash-map comparison ignores iteration order).
  friend bool operator==(const LedgerState&, const LedgerState&) = default;
};

// True if `result` is the first execution of a transfer that changed ledger
// state (a new transfer, or a newly recorded failure). Exactly these transfers
// are written to the WAL; replays and stateless rejections change nothing.
constexpr bool changed_state(const TransferResult& result) {
  return !result.replayed && is_recorded_outcome(result.status);
}

// A double-entry ledger as a deterministic state machine.
//
// Every method is a pure function of (current state, arguments): it never
// reads a clock, draws a random number or does I/O. The caller supplies `now`.
// So the same sequence of calls always produces the same results and the same
// state, which is what lets the ledger be rebuilt by replaying a write-ahead log
// and tested under deterministic simulation.
//
// Not thread-safe: the server applies commands one at a time.
class Ledger {
 public:
  Ledger() = default;

  // Resumes from a previously saved state, such as a snapshot loaded during
  // recovery. The caller must already have verified it: check_invariants(state)
  // must be empty.
  explicit Ledger(LedgerState state) : state_(std::move(state)) {}

  Status create_account(const AccountSpec& spec) noexcept;

  // Moves req.amount from req.debit_account to req.credit_account, with at most
  // one effect per idempotency key. The checks and their order are in
  // DESIGN.md §4.1.
  //
  // `now` is the caller's wall-clock reading. The transfer is stamped
  // max(now, last_timestamp + 1), so timestamps stay strictly increasing even
  // if the wall clock jumps backwards.
  //
  // noexcept: if allocation fails part-way, the process terminates rather than
  // keep a half-applied transfer. Recovery then rebuilds from the WAL.
  TransferResult transfer(const TransferRequest& req, Timestamp now) noexcept;

  std::optional<Account> find_account(AccountId id) const;
  std::optional<Transfer> find_transfer(TransferId id) const;

  const LedgerState& state() const { return state_; }

 private:
  static Status validate(const TransferRequest& req);           // steps 1-5: request only
  TransferResult execute(const TransferRequest& req, Timestamp now);  // steps 7-11: state

  LedgerState state_;
};

}  // namespace ledger
