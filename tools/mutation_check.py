#!/usr/bin/env python3
"""Mutation check: do the tests catch realistic bugs?

Each mutant is a small source edit that reproduces a bug real ledgers and
storage engines have shipped. For each one, the script applies the edit,
rebuilds, runs the test binary, and records which tests failed. Then it
restores the source. A mutant that SURVIVES is a hole in the test suite.

This is a pass/fail check, not the time-to-find measurement planned for
Week 4 (DESIGN.md section 8.1).

Usage (from the repository root, after `cmake --preset dev`):
    python tools/mutation_check.py              # all mutants
    python tools/mutation_check.py S1 S3        # selected mutants
Exit status: 0 if every mutant was caught, 1 otherwise.
"""

import pathlib
import re
import subprocess
import sys
from dataclasses import dataclass

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build" / "dev"
TEST_TIMEOUT_S = 900


@dataclass
class Mutant:
    id: str
    description: str
    file: str
    edits: list  # (old, new) exact-text replacements; each old must occur exactly once


MUTANTS = [
    # ---- ledger core (Week 1)
    Mutant("L1", "no insufficient-funds check (and its backstop assert removed)", "src/core/ledger.cc", [
        ("if (!debit.allow_negative && debit.balance() < req.amount) {", "if (false) {"),
        ("  LEDGER_ASSERT(debit.allow_negative || debit.balance() >= 0);\n", ""),
    ]),
    Mutant("L2", "overflow check off by one", "src/core/ledger.cc", [
        ("return total > kMaxAmount - amount;", "return total >= kMaxAmount - amount;"),
    ]),
    Mutant("L3", "state-dependent failures not recorded under the key", "src/core/ledger.cc", [
        ("  state_.idempotency.emplace(req.key, IdempotencyRecord{.request = req, .result = result});",
         "  if (result.status == Status::kOk) state_.idempotency.emplace(req.key, IdempotencyRecord{.request = req, .result = result});"),
    ]),
    Mutant("L4", "timestamp taken straight from the wall clock (no clamp)", "src/core/ledger.cc", [
        ("const Timestamp timestamp = std::max(now, state_.last_timestamp + 1);",
         "const Timestamp timestamp = now;"),
    ]),
    Mutant("L5", "key reuse with different parameters not detected", "src/core/ledger.cc", [
        ("if (record.request != req) return", "if (false) return"),
    ]),
    Mutant("L6", "replayed result not flagged as replayed", "src/core/ledger.cc", [
        ("replay.replayed = true;", "replay.replayed = false;"),
    ]),
    # ---- storage (Week 2)
    Mutant("S1", "commit acknowledges without fsync", "src/storage/durable_ledger.cc", [
        ("  if (active_->sync() != IoStatus::kOk) return fail();\n", ""),
    ]),
    Mutant("S2", "WAL CRC does not cover the header (length field)", "src/storage/wal.cc", [
        ("crc32c(std::span(out).subspan(start))", "crc32c(std::span(out).subspan(start + kWalHeaderSize))"),
        ("crc32c(rest.subspan(0, kWalHeaderSize + payload_size))", "crc32c(rest.subspan(kWalHeaderSize, payload_size))"),
    ]),
    Mutant("S3", "torn tail not truncated; new records appended after the garbage", "src/storage/durable_ledger.cc", [
        ('      if (file.value->truncate(offset) != IoStatus::kOk) return io_error("cannot truncate " + name);\n', ""),
        ("      db->active_size_ = offset;", "      db->active_size_ = data.size();"),
    ]),
    Mutant("S4", "snapshot renamed into place before its data is synced", "src/storage/durable_ledger.cc", [
        ("    if (tmp.value->sync() != IoStatus::kOk) return fail();\n", ""),
    ]),
    Mutant("S5", "recovery does not sync what it read back after a process crash", "src/storage/durable_ledger.cc", [
        ('    if (file.value->sync() != IoStatus::kOk) return io_error("cannot sync " + name);\n', ""),
    ]),
    Mutant("S6", "checkpoint skips sync_namespace (new segment not durable)", "src/storage/durable_ledger.cc", [
        ("  if (disk_.sync_namespace() != IoStatus::kOk) return fail();\n", ""),
    ]),
    Mutant("S7", "recorded failures not written to the WAL", "src/storage/durable_ledger.cc", [
        ("  if (changed_state(result)) log(", "  if (result.status == Status::kOk && !result.replayed) log("),
    ]),
    Mutant("S8", "damaged synced record silently truncated (no durable_lsn check)", "src/storage/durable_ledger.cc", [
        ("if (later && later->record.lsn > expect && later->record.durable_lsn >= expect) {",
         "if (later && false) {"),
    ]),
]


def test_binary() -> pathlib.Path:
    for name in ("ledger_tests.exe", "ledger_tests"):
        path = BUILD_DIR / "tests" / name
        if path.exists():
            return path
    sys.exit(f"test binary not found under {BUILD_DIR}; run `cmake --preset dev` and build first")


def build() -> tuple[bool, str]:
    r = subprocess.run(["cmake", "--build", str(BUILD_DIR)], capture_output=True, text=True)
    return r.returncode == 0, r.stdout + r.stderr


def run_tests() -> tuple[int, str]:
    try:
        r = subprocess.run([str(test_binary()), "--gtest_brief=1"], capture_output=True, text=True,
                           timeout=TEST_TIMEOUT_S)
        return r.returncode, r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return -1, "timed out"


def check(m: Mutant) -> tuple[str, str]:
    path = ROOT / m.file
    original = path.read_text(encoding="utf-8")
    mutated = original
    for old, new in m.edits:
        if mutated.count(old) != 1:
            return "ERROR", f"edit target found {mutated.count(old)} times (expected 1): {old.strip()[:60]}"
        mutated = mutated.replace(old, new)
    try:
        path.write_text(mutated, encoding="utf-8", newline="")
        ok, log = build()
        if not ok:
            first_error = next((l for l in log.splitlines() if "error" in l), "unknown error")
            return "ERROR", "mutant does not compile: " + first_error.strip()[:120]
        code, out = run_tests()
        failed = sorted(set(re.findall(r"^\[  FAILED  \] ([A-Za-z]\w*\.\w+)", out, re.M)))
        if failed:
            return "CAUGHT", ", ".join(failed)
        if code != 0:
            return "CAUGHT", f"test binary exited with {code} (crash or assert)"
        return "SURVIVED", ""
    finally:
        path.write_text(original, encoding="utf-8", newline="")


def main(argv: list[str]) -> int:
    selected = [m for m in MUTANTS if len(argv) == 1 or m.id in argv[1:]]
    if not selected:
        sys.exit(f"no such mutant; known: {', '.join(m.id for m in MUTANTS)}")
    ok, log = build()
    if not ok:
        sys.exit("the unmodified tree does not build:\n" + log)

    results = []
    for m in selected:
        verdict, detail = check(m)
        results.append((m, verdict, detail))
        print(f"{m.id:3} {verdict:8} {m.description}", flush=True)

    build()  # leave the build matching the restored sources
    print("\n| Mutant | Bug | Result | Caught by |\n|---|---|---|---|")
    for m, verdict, detail in results:
        print(f"| {m.id} | {m.description} | {verdict} | {detail} |")
    return 0 if all(v == "CAUGHT" for _, v, _ in results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
