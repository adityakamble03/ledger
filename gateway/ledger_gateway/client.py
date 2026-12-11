"""A UDP client for the ledger server, with retries (DESIGN.md section 8).

A retry resends the same request, with the same idempotency key, under the
same op_id and a higher attempt number, so a lost reply never causes a second
payment. If no reply comes after every attempt the outcome is UNKNOWN: the
request may or may not have executed, and only a retry with the same key can
find out.
"""

from __future__ import annotations

import socket
import time
from dataclasses import dataclass

from .protocol import AccountSpec, Reply, Transfer, decode_reply, encode_request


@dataclass(frozen=True)
class Unknown:
    """No reply after every attempt."""
    attempts: int


class LedgerClient:
    def __init__(self, host: str, port: int, *, timeout: float = 0.2, attempts: int = 8):
        self._server = (host, port)
        self._timeout = timeout
        self._attempts = attempts
        self._next_op = 1
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._sock.bind(("127.0.0.1" if host in ("127.0.0.1", "localhost") else "0.0.0.0", 0))

    def close(self) -> None:
        self._sock.close()

    def __enter__(self) -> "LedgerClient":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def create_account(self, spec: AccountSpec) -> Reply | Unknown:
        return self._call(spec)

    def transfer(self, transfer: Transfer) -> Reply | Unknown:
        return self._call(transfer)

    def _call(self, body: AccountSpec | Transfer) -> Reply | Unknown:
        op_id, self._next_op = self._next_op, self._next_op + 1
        timeout = self._timeout
        for attempt in range(1, self._attempts + 1):
            self._sock.sendto(encode_request(op_id, attempt, body), self._server)
            deadline = time.monotonic() + timeout
            while (left := deadline - time.monotonic()) > 0:
                self._sock.settimeout(left)
                try:
                    data, _ = self._sock.recvfrom(2048)
                except (socket.timeout, ConnectionResetError):
                    break
                reply = decode_reply(data)
                if reply is not None and reply.op_id == op_id:  # any attempt's reply will do
                    return reply
            timeout = min(timeout * 2, 2.0)
        return Unknown(self._attempts)
