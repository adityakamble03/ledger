#include "storage/wal.h"

#include <cstdio>
#include <utility>

#include "common/assert.h"
#include "common/planted_bugs.h"
#include "storage/bytes.h"
#include "storage/crc32c.h"

namespace ledger::storage {
namespace {

constexpr std::uint8_t kCreateAccountTag = 1;
constexpr std::uint8_t kTransferTag = 2;
constexpr std::string_view kSegmentPrefix = "wal-";
constexpr std::size_t kSegmentDigits = 20;  // enough for any uint64

void encode_command(ByteWriter& w, const Command& command) {
  if (const auto* c = std::get_if<CreateAccountCommand>(&command)) {
    w.u8(kCreateAccountTag);
    w.u64(c->spec.id);
    w.u16(c->spec.currency);
    w.u8(c->spec.allow_negative ? 1 : 0);
    return;
  }
  const auto& t = std::get<TransferCommand>(command);
  w.u8(kTransferTag);
  w.i64(t.now);
  w.u64(t.request.key.hi);
  w.u64(t.request.key.lo);
  w.u64(t.request.debit_account);
  w.u64(t.request.credit_account);
  w.i64(t.request.amount);
  w.u16(t.request.currency);
}

// Rejects anything that is not exactly one well-formed command.
std::optional<Command> decode_command(std::span<const std::byte> payload) {
  ByteReader r(payload);
  Command command;
  switch (r.u8()) {
    case kCreateAccountTag: {
      CreateAccountCommand c;
      c.spec.id = r.u64();
      c.spec.currency = r.u16();
      const std::uint8_t allow_negative = r.u8();
      if (allow_negative > 1) return std::nullopt;
      c.spec.allow_negative = allow_negative == 1;
      command = c;
      break;
    }
    case kTransferTag: {
      TransferCommand t;
      t.now = r.i64();
      t.request.key.hi = r.u64();
      t.request.key.lo = r.u64();
      t.request.debit_account = r.u64();
      t.request.credit_account = r.u64();
      t.request.amount = r.i64();
      t.request.currency = r.u16();
      command = t;
      break;
    }
    default:
      return std::nullopt;
  }
  if (!r.ok() || r.remaining() != 0) return std::nullopt;
  return command;
}

}  // namespace

void append_record(std::vector<std::byte>& out, const WalRecord& record) {
  LEDGER_ASSERT(record.lsn > 0 && record.durable_lsn < record.lsn);

  std::vector<std::byte> payload;
  ByteWriter p(payload);
  encode_command(p, record.command);
  LEDGER_ASSERT(!payload.empty() && payload.size() <= kMaxPayloadSize);

  const std::size_t start = out.size();
  ByteWriter w(out);
  w.u32(kWalMagic);
  w.u32(static_cast<std::uint32_t>(payload.size()));
  w.u64(record.lsn);
  w.u64(record.durable_lsn);
  w.bytes(payload);
  const std::uint32_t crc = crc32c(std::span(out).subspan(start));
  w.u32(crc);
}

std::optional<ParsedRecord> parse_record(std::span<const std::byte> data, std::size_t offset) {
  if (offset > data.size() || data.size() - offset < kWalHeaderSize + kWalTrailerSize) {
    return std::nullopt;
  }
  const std::span<const std::byte> rest = data.subspan(offset);
  ByteReader header(rest);
  if (header.u32() != kWalMagic) return std::nullopt;
  const std::uint32_t payload_size = header.u32();
  if (payload_size == 0 || payload_size > kMaxPayloadSize) return std::nullopt;
  const std::size_t total = kWalHeaderSize + payload_size + kWalTrailerSize;
  if (rest.size() < total) return std::nullopt;

  WalRecord record;
  record.lsn = header.u64();
  record.durable_lsn = header.u64();

  ByteReader trailer(rest.subspan(kWalHeaderSize + payload_size, kWalTrailerSize));
  if (trailer.u32() != crc32c(rest.subspan(0, kWalHeaderSize + payload_size))) return std::nullopt;

  std::optional<Command> command = decode_command(rest.subspan(kWalHeaderSize, payload_size));
  if (!command) return std::nullopt;
  if (record.lsn == 0 || record.durable_lsn >= record.lsn) return std::nullopt;
  record.command = std::move(*command);
  return ParsedRecord{.record = std::move(record), .size = total};
}

std::string segment_name(Lsn first_lsn) {
  char buf[64];
  // Planted bug B4 (DESIGN.md §8.1): no zero-padding, so "wal-100" sorts
  // before "wal-99".
  std::snprintf(buf, sizeof buf, LEDGER_PLANTED(kUnpaddedSegmentNames) ? "wal-%llu" : "wal-%020llu",
                static_cast<unsigned long long>(first_lsn));
  return buf;
}

std::optional<Lsn> parse_segment_name(std::string_view name) {
  const bool size_ok = LEDGER_PLANTED(kUnpaddedSegmentNames)
                           ? name.size() > kSegmentPrefix.size() && name.size() <= kSegmentPrefix.size() + kSegmentDigits
                           : name.size() == kSegmentPrefix.size() + kSegmentDigits;
  if (!size_ok || name.substr(0, kSegmentPrefix.size()) != kSegmentPrefix) {
    return std::nullopt;
  }
  Lsn value = 0;
  for (char c : name.substr(kSegmentPrefix.size())) {
    if (c < '0' || c > '9') return std::nullopt;
    const auto digit = static_cast<Lsn>(c - '0');
    if (value > (UINT64_MAX - digit) / 10) return std::nullopt;  // overflow
    value = value * 10 + digit;
  }
  return value;
}

}  // namespace ledger::storage
