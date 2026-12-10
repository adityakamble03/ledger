#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "core/ledger.h"
#include "storage/wal.h"

namespace ledger::storage {

inline constexpr std::string_view kSnapshotName = "snapshot";
inline constexpr std::string_view kSnapshotTmpName = "snapshot.tmp";

// Snapshot file, little-endian:
//
//   | magic u32 | version u32 | covered_lsn u64 | payload_len u64 | payload | crc32c u32 |
//
// The payload is the LedgerState with every collection in sorted order, so
// the same state always encodes to the same bytes (rule R7).
// covered_lsn = the last WAL record reflected in the state.
inline constexpr std::uint32_t kSnapshotMagic = 0x504E534C;  // bytes "LSNP"
inline constexpr std::uint32_t kSnapshotVersion = 1;

std::vector<std::byte> encode_snapshot(const LedgerState& state, Lsn covered_lsn);

struct DecodedSnapshot {
  LedgerState state;
  Lsn covered_lsn = 0;
};

// Returns nullopt unless `data` is an intact snapshot (magic, version, length,
// CRC, and a payload that decodes exactly). Decoding does NOT check ledger
// invariants; recovery runs check_invariants() on the result separately.
std::optional<DecodedSnapshot> decode_snapshot(std::span<const std::byte> data);

}  // namespace ledger::storage
