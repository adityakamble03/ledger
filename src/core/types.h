#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>

namespace ledger {

using AccountId = std::uint64_t;   // chosen by the client; 0 is invalid
using TransferId = std::uint64_t;  // assigned by the ledger, dense: 1, 2, 3, ...
using Amount = std::int64_t;       // minor units (e.g. cents); transfers require > 0
using Timestamp = std::int64_t;    // nanoseconds since the Unix epoch, assigned by the ledger
using Currency = std::uint16_t;    // ISO 4217 numeric code, 1..999

namespace currency {
inline constexpr Currency kUSD = 840;
inline constexpr Currency kEUR = 978;
inline constexpr Currency kJPY = 392;
}  // namespace currency

constexpr bool is_valid_currency(Currency c) { return c >= 1 && c <= 999; }

// 128-bit client-supplied idempotency key (a UUID, or a truncated hash of the
// payment intent). The all-zero key means "missing" and is rejected.
struct IdempotencyKey {
  std::uint64_t hi = 0;
  std::uint64_t lo = 0;

  constexpr bool is_zero() const { return hi == 0 && lo == 0; }
  friend constexpr auto operator<=>(const IdempotencyKey&, const IdempotencyKey&) = default;
};

struct IdempotencyKeyHash {
  std::size_t operator()(const IdempotencyKey& k) const noexcept;
};

std::string to_string(const IdempotencyKey& k);  // "0x<hi><lo>" in hex

enum class Status : std::uint8_t {
  kOk = 0,

  // Rejected before execution. These depend only on the request, so they
  // are never recorded under the idempotency key (DESIGN.md §4.1).
  kMissingIdempotencyKey,
  kInvalidAccountId,
  kSameAccount,
  kInvalidAmount,
  kInvalidCurrency,

  // The key was already used with different parameters. No effect, not recorded.
  kIdempotencyKeyReused,

  // Outcomes of execution. These depend on ledger state, so the first one is
  // recorded and every retry with the same key gets it back.
  kAccountNotFound,
  kCurrencyMismatch,
  kInsufficientFunds,
  kOverflow,

  // Account creation.
  kAccountExists,      // same id and same fields: a retry, safe to treat as success
  kAccountIdConflict,  // same id, different fields
};

const char* to_string(Status s);
std::ostream& operator<<(std::ostream& os, Status s);

// True for results that the idempotency table stores (kOk and the
// state-dependent failures).
constexpr bool is_recorded_outcome(Status s) {
  switch (s) {
    case Status::kOk:
    case Status::kAccountNotFound:
    case Status::kCurrencyMismatch:
    case Status::kInsufficientFunds:
    case Status::kOverflow:
      return true;
    default:
      return false;
  }
}

struct AccountSpec {
  AccountId id = 0;
  Currency currency = 0;
  // Lets the balance go below zero. Use for accounts that model the outside
  // world (e.g. a bank settlement account): money enters the ledger only by
  // being debited from one of these.
  bool allow_negative = false;

  friend bool operator==(const AccountSpec&, const AccountSpec&) = default;
};

struct Account {
  AccountId id = 0;
  Currency currency = 0;
  bool allow_negative = false;
  Amount debits = 0;   // total ever moved out; never decreases
  Amount credits = 0;  // total ever moved in;  never decreases

  // Cannot overflow: debits and credits are both in [0, INT64_MAX].
  Amount balance() const { return credits - debits; }

  friend bool operator==(const Account&, const Account&) = default;
};

struct TransferRequest {
  IdempotencyKey key{};
  AccountId debit_account = 0;   // money leaves this account
  AccountId credit_account = 0;  // money enters this account
  Amount amount = 0;
  Currency currency = 0;  // must equal the currency of both accounts

  friend bool operator==(const TransferRequest&, const TransferRequest&) = default;
};

struct Transfer {
  TransferId id = 0;
  IdempotencyKey key{};
  AccountId debit_account = 0;
  AccountId credit_account = 0;
  Amount amount = 0;
  Currency currency = 0;
  Timestamp timestamp = 0;

  friend bool operator==(const Transfer&, const Transfer&) = default;
};

struct TransferResult {
  Status status = Status::kOk;
  TransferId transfer_id = 0;  // non-zero iff status == kOk
  bool replayed = false;       // served from the idempotency table, not executed now

  friend bool operator==(const TransferResult&, const TransferResult&) = default;
};

std::ostream& operator<<(std::ostream& os, const TransferResult& r);

struct IdempotencyRecord {
  TransferRequest request{};  // exact parameters of the first execution
  TransferResult result{};    // as first returned (replayed == false)

  friend bool operator==(const IdempotencyRecord&, const IdempotencyRecord&) = default;
};

}  // namespace ledger
