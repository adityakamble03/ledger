#!/usr/bin/env python3
"""Mutation check: do the tests catch realistic bugs?

Each mutant is a small source edit that reproduces a bug real ledgers and
storage engines have shipped. For each one, the script applies the edit,
rebuilds, and runs two independent detectors, then restores the source:

  tests      the GoogleTest suite, minus the end-to-end simulation tests;
  simulator  ledger_sim over seeds 1..N, stopping at the first failing seed.

A mutant that neither detector catches SURVIVES: a hole in the testing.

This is a pass/fail check. The simulator column shows the first failing
seed; it is not a time-to-find measurement (no baselines, a single seed
order, no timing). That is bench/time_to_find.py (DESIGN.md section 8.1).

Usage (from the repository root, after configuring the preset):
    python tools/mutation_check.py                          # all mutants, dev build, 200 seeds
    python tools/mutation_check.py --preset=release S1 W1   # selected mutants
    python tools/mutation_check.py --sim-seeds=500
Exit status: 0 if every mutant was caught, 1 otherwise.
"""

import pathlib
import re
import subprocess
import sys
from dataclasses import dataclass

ROOT = pathlib.Path(__file__).resolve().parent.parent
BUILD_DIR = ROOT / "build" / "dev"  # set from --preset in main()
SIM_SEEDS = 200                     # set from --sim-seeds in main()
TEST_TIMEOUT_S = 900


@dataclass
class Mutant:
    id: str
    description: str
    file: str
    edits: list  # (old, new) exact-text replacements; each old must occur exactly once


MUTANTS = [
    # ---- ledger core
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
        ("  return a == b;", "  return a.key == b.key;"),
    ]),
    Mutant("L6", "replayed result not flagged as replayed", "src/core/ledger.cc", [
        ("replay.replayed = true;", "replay.replayed = false;"),
    ]),
    # ---- storage
    Mutant("S1", "commit acknowledges without fsync", "src/storage/durable_ledger.cc", [
        ("  IoStatus synced = active_->sync();", "  IoStatus synced = IoStatus::kOk;"),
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
    # ---- server
    Mutant("W1", "server replies before the group commit (planted bug B1)", "src/server/server.cc", [
        ("  if (wait_lsn <= store_->durable_lsn()) {", "  if (true) {"),
    ]),
    Mutant("W2", "a successful command's reply waits only for the records before its own", "src/server/server.cc", [
        ("  const storage::Lsn wait_lsn = store_->last_lsn();",
         "  const storage::Lsn wait_lsn = store_->last_lsn() - (reply.status == Status::kOk ? 1 : 0);"),
    ]),
]


def binary(subdir: str, name: str) -> pathlib.Path:
    for candidate in (name + ".exe", name):
        path = BUILD_DIR / subdir / candidate
        if path.exists():
            return path
    sys.exit(f"{name} not found under {BUILD_DIR}; configure the preset and build first")


def build() -> tuple[bool, str]:
    r = subprocess.run(["cmake", "--build", str(BUILD_DIR)], capture_output=True, text=True)
    return r.returncode == 0, r.stdout + r.stderr


def run_tests() -> str:
    """Failed test names, or a description of a crash; empty if all passed."""
    try:
        r = subprocess.run([str(binary("tests", "ledger_tests")), "--gtest_brief=1",
                            "--gtest_filter=-SimulatorTest.*"],
                           capture_output=True, text=True, timeout=TEST_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        return "timed out"
    failed = sorted(set(re.findall(r"^\[  FAILED  \] ([A-Za-z]\w*\.\w+)", r.stdout, re.M)))
    if failed:
        return ", ".join(failed)
    return f"test binary exited with {r.returncode} (crash or assert)" if r.returncode != 0 else ""


def run_simulator() -> str:
    """'seed N: <invariant>' for the first failing seed; empty if all passed."""
    try:
        r = subprocess.run([str(binary("src", "ledger_sim")), f"--seeds=1..{SIM_SEEDS}", "--verbose",
                            "--stop-on-failure"], capture_output=True, text=True, timeout=TEST_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        return "timed out"
    m = re.search(r"^FAILED seed (\d+): (\S+) violated", r.stdout, re.M)
    if m:
        return f"seed {m.group(1)}: {m.group(2)}"
    if r.returncode != 0:
        passed = re.findall(r"^seed (\d+) PASS", r.stdout, re.M)
        seed = int(passed[-1]) + 1 if passed else 1
        return f"seed {seed}: crashed (exit {r.returncode})"
    return ""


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
            return "ERROR", ("mutant does not compile: " + first_error.strip()[:120], "")
        tests, simulator = run_tests(), run_simulator()
        return ("CAUGHT" if tests or simulator else "SURVIVED"), (tests, simulator)
    finally:
        path.write_text(original, encoding="utf-8", newline="")


def main(argv: list[str]) -> int:
    global BUILD_DIR, SIM_SEEDS
    ids = []
    for arg in argv[1:]:
        if arg.startswith("--preset="):
            BUILD_DIR = ROOT / "build" / arg.split("=", 1)[1]
        elif arg.startswith("--sim-seeds="):
            SIM_SEEDS = int(arg.split("=", 1)[1])
        else:
            ids.append(arg)
    selected = [m for m in MUTANTS if not ids or m.id in ids]
    if not selected:
        sys.exit(f"no such mutant; known: {', '.join(m.id for m in MUTANTS)}")
    ok, log = build()
    if not ok:
        sys.exit("the unmodified tree does not build:\n" + log)

    results = []
    for m in selected:
        verdict, (tests, simulator) = check(m)
        results.append((m, verdict, tests, simulator))
        print(f"{m.id:3} {verdict:8} {m.description}", flush=True)

    build()  # leave the build matching the restored sources
    print(f"\n| Mutant | Bug | Result | Tests that fail (simulation tests excluded) | "
          f"Simulator, seeds 1..{SIM_SEEDS}: first failure |\n|---|---|---|---|---|")
    for m, verdict, tests, simulator in results:
        print(f"| {m.id} | {m.description} | {verdict} | {tests or 'none'} | {simulator or 'none'} |")
    return 0 if all(v == "CAUGHT" for _, v, _, _ in results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
