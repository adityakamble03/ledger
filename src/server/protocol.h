#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "core/types.h"

namespace ledger::server {

// Client <-> server messages, one per datagram. Little-endian, encoded field
// by field (DESIGN.md §8). gateway/ledger_gateway/protocol.py encodes the same
// bytes independently; both test suites pin them:
//
//   request: | version u8 | type u8 | op_id u64 | attempt u32 | body |
//            type 1 = create account:  id u64, currency u16, allow_negative u8
//            type 2 = transfer:        key hi u64, key lo u64, debit u64,
//                                      credit u64, amount i64, currency u16
//   reply:   | version u8 | type u8 | op_id u64 | attempt u32 |
//            status u8 | transfer_id u64 | replayed u8 |
//            type 0x81 = create-account reply, 0x82 = transfer reply
//
// op_id and attempt are chosen by the client and echoed in the reply, so the
// client can match replies to requests. They identify a *message*, not an
// operation's effect: deduplication is by idempotency key, never by op_id or
// attempt.
inline constexpr std::uint8_t kProtocolVersion = 1;

using RequestBody = std::variant<AccountSpec, TransferRequest>;

struct Request {
  std::uint64_t op_id = 0;
  std::uint32_t attempt = 0;  // 1 for the first send, 2 for the first retry, ...
  RequestBody body{};

  friend bool operator==(const Request&, const Request&) = default;
};

enum class ReplyKind : std::uint8_t { kCreateAccount = 0x81, kTransfer = 0x82 };

struct Reply {
  std::uint64_t op_id = 0;
  std::uint32_t attempt = 0;
  ReplyKind kind = ReplyKind::kTransfer;
  Status status = Status::kOk;
  TransferId transfer_id = 0;  // transfers only
  bool replayed = false;       // transfers only

  friend bool operator==(const Reply&, const Reply&) = default;
};

std::vector<std::byte> encode(const Request& request);
std::vector<std::byte> encode(const Reply& reply);

// nullopt unless `bytes` is exactly one well-formed message of that kind.
std::optional<Request> decode_request(std::span<const std::byte> bytes);
std::optional<Reply> decode_reply(std::span<const std::byte> bytes);

}  // namespace ledger::server
