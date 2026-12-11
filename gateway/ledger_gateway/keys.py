"""Intent-derived idempotency keys (DESIGN.md section 9.3).

key = SHA-256( lp(task_id) || lp(line_item_id) || lp(attempt) )[0:16]

lp() is length-prefixed, so ("ab", "c") and ("a", "bc") differ. SHA-256, not
Python's hash(): string hashing is randomized per process, so keys would change
when the gateway restarts and every retry after a restart would pay again.
"""

from __future__ import annotations

import hashlib
import os


def _lp(value: str) -> bytes:
    data = value.encode("utf-8")
    return len(data).to_bytes(4, "big") + data


def _split(digest: bytes) -> tuple[int, int]:
    return int.from_bytes(digest[0:8], "big"), int.from_bytes(digest[8:16], "big")


def intent_key(task_id: str, line_item_id: str, attempt: int) -> tuple[int, int]:
    """One line item, one key: however a retry is phrased, it pays at most once."""
    return _split(hashlib.sha256(_lp(task_id) + _lp(line_item_id) + _lp(str(attempt))).digest())


def call_key(task_id: str, payee: str, amount: int, purpose: str) -> tuple[int, int]:
    """The original spec's key, H(task_id, payee, amount, purpose). A rephrased
    purpose or a jittered amount gives a new key, and so a second payment."""
    return _split(hashlib.sha256(_lp(task_id) + _lp(payee) + _lp(str(amount)) + _lp(purpose)).digest())


def random_key(rng=None) -> tuple[int, int]:
    """A fresh key per call: the naive integration. Every retry pays again."""
    digest = rng.randbytes(16) if rng is not None else os.urandom(16)
    hi, lo = _split(digest)
    return (hi, lo) if (hi, lo) != (0, 0) else (0, 1)
