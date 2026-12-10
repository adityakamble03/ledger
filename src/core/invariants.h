#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/ledger.h"

namespace ledger {

// Numbering matches DESIGN.md §5.1.
enum class Invariant : std::uint8_t {
  kConservation,           // I1: per currency, sum of credits == sum of debits
  kBalanceMatchesHistory,  // I2: account totals == sums over the transfer log
  kNonNegativeBalance,     // I3: accounts without allow_negative stay >= 0
  kIdempotency,            // I4: one key => at most one effect; records consistent
  kTransferLog,            // I5: dense ids, increasing timestamps, valid references
};

const char* to_string(Invariant inv);

struct Violation {
  Invariant invariant;
  std::string detail;
};

// Full audit of `state`, in O(accounts + transfers + idempotency records).
// Returns every violation found; an empty result means the state is consistent.
// Output order is deterministic (it never depends on hash-map iteration order),
// so a replayed seed prints exactly the same report.
std::vector<Violation> check_invariants(const LedgerState& state);

// One violation per line, for test failure messages and simulator reports.
std::string format_violations(const std::vector<Violation>& violations);

}  // namespace ledger
