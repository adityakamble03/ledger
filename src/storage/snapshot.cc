#include "storage/snapshot.h"

#include <algorithm>
#include <utility>

#include "storage/bytes.h"
#include "storage/crc32c.h"

namespace ledger::storage {
namespace {

constexpr std::size_t kHeaderSize = 4 + 4 + 8 + 8;
constexpr std::size_t kTrailerSize = 4;
// Encoded sizes, used to reject implausible counts before allocating.
constexpr std::size_t kAccountSize = 8 + 2 + 1 + 8 + 8;
constexpr std::size_t kTransferSize = 8 + 16 + 8 + 8 + 8 + 2 + 8;
constexpr std::size_t kRecordSize = 16 + 8 + 8 + 8 + 2 + 1 + 8;

void encode_state(ByteWriter& w, const LedgerState& s) {
  w.i64(s.last_timestamp);

  std::vector<const Account*> accounts;
  accounts.reserve(s.accounts.size());
  for (const auto& entry : s.accounts) accounts.push_back(&entry.second);
  std::sort(accounts.begin(), accounts.end(),
            [](const Account* a, const Account* b) { return a->id < b->id; });
  w.u64(accounts.size());
  for (const Account* a : accounts) {
    w.u64(a->id);
    w.u16(a->currency);
    w.u8(a->allow_negative ? 1 : 0);
    w.i64(a->debits);
    w.i64(a->credits);
  }

  w.u64(s.transfers.size());
  for (const Transfer& t : s.transfers) {
    w.u64(t.id);
    w.u64(t.key.hi);
    w.u64(t.key.lo);
    w.u64(t.debit_account);
    w.u64(t.credit_account);
    w.i64(t.amount);
    w.u16(t.currency);
    w.i64(t.timestamp);
  }

  std::vector<std::pair<IdempotencyKey, const IdempotencyRecord*>> records;
  records.reserve(s.idempotency.size());
  for (const auto& [key, record] : s.idempotency) records.emplace_back(key, &record);
  std::sort(records.begin(), records.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  w.u64(records.size());
  for (const auto& [key, r] : records) {
    w.u64(key.hi);
    w.u64(key.lo);
    w.u64(r->request.debit_account);
    w.u64(r->request.credit_account);
    w.i64(r->request.amount);
    w.u16(r->request.currency);
    w.u8(static_cast<std::uint8_t>(r->result.status));
    w.u64(r->result.transfer_id);
  }
}

bool count_fits(const ByteReader& r, std::uint64_t count, std::size_t item_size) {
  return count <= r.remaining() / item_size;
}

std::optional<LedgerState> decode_state(std::span<const std::byte> payload) {
  ByteReader r(payload);
  LedgerState s;
  s.last_timestamp = r.i64();

  const std::uint64_t n_accounts = r.u64();
  if (!r.ok() || !count_fits(r, n_accounts, kAccountSize)) return std::nullopt;
  for (std::uint64_t i = 0; i < n_accounts; ++i) {
    Account a;
    a.id = r.u64();
    a.currency = r.u16();
    const std::uint8_t allow_negative = r.u8();
    a.debits = r.i64();
    a.credits = r.i64();
    if (allow_negative > 1) return std::nullopt;
    a.allow_negative = allow_negative == 1;
    if (!s.accounts.emplace(a.id, a).second) return std::nullopt;  // duplicate id
  }

  const std::uint64_t n_transfers = r.u64();
  if (!r.ok() || !count_fits(r, n_transfers, kTransferSize)) return std::nullopt;
  s.transfers.reserve(static_cast<std::size_t>(n_transfers));
  for (std::uint64_t i = 0; i < n_transfers; ++i) {
    Transfer t;
    t.id = r.u64();
    t.key.hi = r.u64();
    t.key.lo = r.u64();
    t.debit_account = r.u64();
    t.credit_account = r.u64();
    t.amount = r.i64();
    t.currency = r.u16();
    t.timestamp = r.i64();
    s.transfers.push_back(t);
  }

  const std::uint64_t n_records = r.u64();
  if (!r.ok() || !count_fits(r, n_records, kRecordSize)) return std::nullopt;
  for (std::uint64_t i = 0; i < n_records; ++i) {
    IdempotencyRecord rec;
    rec.request.key.hi = r.u64();
    rec.request.key.lo = r.u64();
    rec.request.debit_account = r.u64();
    rec.request.credit_account = r.u64();
    rec.request.amount = r.i64();
    rec.request.currency = r.u16();
    const std::uint8_t status = r.u8();
    rec.result.transfer_id = r.u64();
    if (status > static_cast<std::uint8_t>(Status::kAccountIdConflict)) return std::nullopt;
    rec.result.status = static_cast<Status>(status);
    if (!s.idempotency.emplace(rec.request.key, rec).second) return std::nullopt;  // duplicate key
  }

  if (!r.ok() || r.remaining() != 0) return std::nullopt;
  return s;
}

}  // namespace

std::vector<std::byte> encode_snapshot(const LedgerState& state, Lsn covered_lsn) {
  std::vector<std::byte> payload;
  ByteWriter p(payload);
  encode_state(p, state);

  std::vector<std::byte> out;
  out.reserve(kHeaderSize + payload.size() + kTrailerSize);
  ByteWriter w(out);
  w.u32(kSnapshotMagic);
  w.u32(kSnapshotVersion);
  w.u64(covered_lsn);
  w.u64(payload.size());
  w.bytes(payload);
  w.u32(crc32c(out));
  return out;
}

std::optional<DecodedSnapshot> decode_snapshot(std::span<const std::byte> data) {
  if (data.size() < kHeaderSize + kTrailerSize) return std::nullopt;
  ByteReader header(data);
  if (header.u32() != kSnapshotMagic) return std::nullopt;
  if (header.u32() != kSnapshotVersion) return std::nullopt;
  const Lsn covered_lsn = header.u64();
  const std::uint64_t payload_size = header.u64();
  if (payload_size != data.size() - kHeaderSize - kTrailerSize) return std::nullopt;

  const std::size_t body = kHeaderSize + static_cast<std::size_t>(payload_size);
  ByteReader trailer(data.subspan(body, kTrailerSize));
  if (trailer.u32() != crc32c(data.subspan(0, body))) return std::nullopt;

  std::optional<LedgerState> state =
      decode_state(data.subspan(kHeaderSize, static_cast<std::size_t>(payload_size)));
  if (!state) return std::nullopt;
  return DecodedSnapshot{.state = std::move(*state), .covered_lsn = covered_lsn};
}

}  // namespace ledger::storage
