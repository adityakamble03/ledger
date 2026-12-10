#include "core/types.h"

#include <cstdio>
#include <ostream>

namespace ledger {

std::size_t IdempotencyKeyHash::operator()(const IdempotencyKey& k) const noexcept {
  // SplitMix64 finalizer over both halves. Keys are usually random already,
  // but structured keys such as {0, 1}, {0, 2}, ... must not cluster.
  std::uint64_t x = k.hi ^ (k.lo + 0x9E3779B97F4A7C15ULL + (k.hi << 6) + (k.hi >> 2));
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  x ^= x >> 31;
  return static_cast<std::size_t>(x);
}

std::string to_string(const IdempotencyKey& k) {
  char buf[2 + 32 + 1];
  std::snprintf(buf, sizeof buf, "0x%016llx%016llx", static_cast<unsigned long long>(k.hi),
                static_cast<unsigned long long>(k.lo));
  return buf;
}

const char* to_string(Status s) {
  switch (s) {
    case Status::kOk: return "kOk";
    case Status::kMissingIdempotencyKey: return "kMissingIdempotencyKey";
    case Status::kInvalidAccountId: return "kInvalidAccountId";
    case Status::kSameAccount: return "kSameAccount";
    case Status::kInvalidAmount: return "kInvalidAmount";
    case Status::kInvalidCurrency: return "kInvalidCurrency";
    case Status::kIdempotencyKeyReused: return "kIdempotencyKeyReused";
    case Status::kAccountNotFound: return "kAccountNotFound";
    case Status::kCurrencyMismatch: return "kCurrencyMismatch";
    case Status::kInsufficientFunds: return "kInsufficientFunds";
    case Status::kOverflow: return "kOverflow";
    case Status::kAccountExists: return "kAccountExists";
    case Status::kAccountIdConflict: return "kAccountIdConflict";
  }
  return "<unknown Status>";
}

std::ostream& operator<<(std::ostream& os, Status s) { return os << to_string(s); }

std::ostream& operator<<(std::ostream& os, const TransferResult& r) {
  return os << "{" << r.status << ", transfer_id=" << r.transfer_id
            << ", replayed=" << (r.replayed ? "true" : "false") << "}";
}

}  // namespace ledger
