#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "core/types.h"

namespace ledger::storage {

using Lsn = std::uint64_t;  // log sequence number: 1, 2, 3, ... (0 = none)

// The commands that change ledger state, as written to the WAL. Recovery
// replays them through the same Ledger code that first executed them. The
// ledger is deterministic, so replay rebuilds exactly the same state,
// including the idempotency table and its recorded failures.
struct CreateAccountCommand {
  AccountSpec spec{};
  friend bool operator==(const CreateAccountCommand&, const CreateAccountCommand&) = default;
};

struct TransferCommand {
  TransferRequest request{};
  Timestamp now = 0;  // the clock reading the ledger was given, so replay assigns the same timestamp
  friend bool operator==(const TransferCommand&, const TransferCommand&) = default;
};

using Command = std::variant<CreateAccountCommand, TransferCommand>;

struct WalRecord {
  Lsn lsn = 0;
  // The highest LSN known to be durable (synced) when this record was
  // appended; always < lsn. If a later record is intact and says LSN n was
  // durable, then an unreadable record at or before n is damage to synced
  // data, not a torn write. See DESIGN.md §6.
  Lsn durable_lsn = 0;
  Command command{};
  friend bool operator==(const WalRecord&, const WalRecord&) = default;
};

// On-disk record, little-endian:
//
//   | magic u32 | payload_len u32 | lsn u64 | durable_lsn u64 | payload | crc32c u32 |
//
// The CRC covers every byte before it, including the length field: a torn
// length must not be able to make garbage look like a record.
inline constexpr std::uint32_t kWalMagic = 0x4C41574C;  // bytes "LWAL"
inline constexpr std::size_t kWalHeaderSize = 4 + 4 + 8 + 8;
inline constexpr std::size_t kWalTrailerSize = 4;
inline constexpr std::uint32_t kMaxPayloadSize = 1024;

// Appends the encoded record to `out`.
void append_record(std::vector<std::byte>& out, const WalRecord& record);

struct ParsedRecord {
  WalRecord record;
  std::size_t size = 0;  // bytes the record occupies on disk
};

// Parses the record starting at `offset`. Returns nullopt unless the bytes
// there are an intact record: right magic, plausible length, complete, CRC
// matches, payload decodes, and 0 <= durable_lsn < lsn. LSN continuity is the
// caller's job.
std::optional<ParsedRecord> parse_record(std::span<const std::byte> data, std::size_t offset);

// WAL segment files are named after the LSN of their first record, zero-padded
// so that name order is LSN order: "wal-00000000000000000001".
std::string segment_name(Lsn first_lsn);
std::optional<Lsn> parse_segment_name(std::string_view name);

}  // namespace ledger::storage
