"""The ledger's wire protocol (src/server/protocol.h), encoded independently.

One message per UDP datagram, little-endian, field by field:

  request: | version u8 | type u8 | op_id u64 | attempt u32 | body |
           type 1 = create account: id u64, currency u16, allow_negative u8
           type 2 = transfer:       key hi u64, key lo u64, debit u64, credit u64,
                                    amount i64, currency u16
  reply:   | version u8 | type u8 | op_id u64 | attempt u32 | status u8 |
           transfer_id u64 | replayed u8 |    type 0x81 = create reply, 0x82 = transfer reply

gateway/tests/test_protocol.py pins the same bytes as tests/server/protocol_test.cc.
"""

from __future__ import annotations

import enum
import struct
from dataclasses import dataclass

VERSION = 1
_HEADER = struct.Struct("<BBQI")
_CREATE = struct.Struct("<QHB")
_TRANSFER = struct.Struct("<QQQQqH")
_REPLY = struct.Struct("<BBQIBQB")


class Status(enum.IntEnum):
    OK = 0
    MISSING_IDEMPOTENCY_KEY = 1
    INVALID_ACCOUNT_ID = 2
    SAME_ACCOUNT = 3
    INVALID_AMOUNT = 4
    INVALID_CURRENCY = 5
    IDEMPOTENCY_KEY_REUSED = 6
    ACCOUNT_NOT_FOUND = 7
    CURRENCY_MISMATCH = 8
    INSUFFICIENT_FUNDS = 9
    OVERFLOW = 10
    ACCOUNT_EXISTS = 11
    ACCOUNT_ID_CONFLICT = 12


@dataclass(frozen=True)
class AccountSpec:
    id: int
    currency: int
    allow_negative: bool = False


@dataclass(frozen=True)
class Transfer:
    key_hi: int
    key_lo: int
    debit: int
    credit: int
    amount: int
    currency: int


@dataclass(frozen=True)
class Reply:
    op_id: int
    attempt: int
    kind: int  # 0x81 create, 0x82 transfer
    status: Status
    transfer_id: int
    replayed: bool


def encode_request(op_id: int, attempt: int, body: AccountSpec | Transfer) -> bytes:
    if isinstance(body, AccountSpec):
        return _HEADER.pack(VERSION, 1, op_id, attempt) + _CREATE.pack(body.id, body.currency, int(body.allow_negative))
    return _HEADER.pack(VERSION, 2, op_id, attempt) + _TRANSFER.pack(
        body.key_hi, body.key_lo, body.debit, body.credit, body.amount, body.currency)


def decode_reply(data: bytes) -> Reply | None:
    """None unless `data` is exactly one well-formed reply, as in the C++ decoder."""
    if len(data) != _REPLY.size:
        return None
    version, kind, op_id, attempt, status, transfer_id, replayed = _REPLY.unpack(data)
    if version != VERSION or kind not in (0x81, 0x82) or replayed not in (0, 1) or status > max(Status):
        return None
    return Reply(op_id, attempt, kind, Status(status), transfer_id, bool(replayed))
