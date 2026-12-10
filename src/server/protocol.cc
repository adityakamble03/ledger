#include "server/protocol.h"

#include "storage/bytes.h"

namespace ledger::server {
namespace {

using storage::ByteReader;
using storage::ByteWriter;

constexpr std::uint8_t kCreateAccountType = 1;
constexpr std::uint8_t kTransferType = 2;
constexpr std::uint8_t kLastStatus = static_cast<std::uint8_t>(Status::kAccountIdConflict);

}  // namespace

std::vector<std::byte> encode(const Request& request) {
  std::vector<std::byte> out;
  ByteWriter w(out);
  w.u8(kProtocolVersion);
  if (const auto* spec = std::get_if<AccountSpec>(&request.body)) {
    w.u8(kCreateAccountType);
    w.u64(request.op_id);
    w.u32(request.attempt);
    w.u64(spec->id);
    w.u16(spec->currency);
    w.u8(spec->allow_negative ? 1 : 0);
  } else {
    const auto& t = std::get<TransferRequest>(request.body);
    w.u8(kTransferType);
    w.u64(request.op_id);
    w.u32(request.attempt);
    w.u64(t.key.hi);
    w.u64(t.key.lo);
    w.u64(t.debit_account);
    w.u64(t.credit_account);
    w.i64(t.amount);
    w.u16(t.currency);
  }
  return out;
}

std::vector<std::byte> encode(const Reply& reply) {
  std::vector<std::byte> out;
  ByteWriter w(out);
  w.u8(kProtocolVersion);
  w.u8(static_cast<std::uint8_t>(reply.kind));
  w.u64(reply.op_id);
  w.u32(reply.attempt);
  w.u8(static_cast<std::uint8_t>(reply.status));
  w.u64(reply.transfer_id);
  w.u8(reply.replayed ? 1 : 0);
  return out;
}

std::optional<Request> decode_request(std::span<const std::byte> bytes) {
  ByteReader r(bytes);
  if (r.u8() != kProtocolVersion) return std::nullopt;
  const std::uint8_t type = r.u8();
  Request request;
  request.op_id = r.u64();
  request.attempt = r.u32();
  if (type == kCreateAccountType) {
    AccountSpec spec;
    spec.id = r.u64();
    spec.currency = r.u16();
    const std::uint8_t allow_negative = r.u8();
    if (allow_negative > 1) return std::nullopt;
    spec.allow_negative = allow_negative == 1;
    request.body = spec;
  } else if (type == kTransferType) {
    TransferRequest t;
    t.key.hi = r.u64();
    t.key.lo = r.u64();
    t.debit_account = r.u64();
    t.credit_account = r.u64();
    t.amount = r.i64();
    t.currency = r.u16();
    request.body = t;
  } else {
    return std::nullopt;
  }
  if (!r.ok() || r.remaining() != 0) return std::nullopt;
  return request;
}

std::optional<Reply> decode_reply(std::span<const std::byte> bytes) {
  ByteReader r(bytes);
  if (r.u8() != kProtocolVersion) return std::nullopt;
  const std::uint8_t type = r.u8();
  if (type != static_cast<std::uint8_t>(ReplyKind::kCreateAccount) &&
      type != static_cast<std::uint8_t>(ReplyKind::kTransfer)) {
    return std::nullopt;
  }
  Reply reply;
  reply.kind = static_cast<ReplyKind>(type);
  reply.op_id = r.u64();
  reply.attempt = r.u32();
  const std::uint8_t status = r.u8();
  reply.transfer_id = r.u64();
  const std::uint8_t replayed = r.u8();
  if (!r.ok() || r.remaining() != 0 || status > kLastStatus || replayed > 1) return std::nullopt;
  reply.status = static_cast<Status>(status);
  reply.replayed = replayed == 1;
  return reply;
}

}  // namespace ledger::server
