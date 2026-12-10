# Ledger

A double-entry payment ledger built to be tested by **deterministic simulation**, with an
**agent-safe payment gateway** in front of it.

> **Status: Week 2 of 6.**
>
> - **Built:** the in-memory ledger core and its durable storage (write-ahead log, crash
>   recovery, snapshots). The storage has been tested on a simulated disk at every crash point.
> - **Designed but not built:** the production disk, the server, the network simulator and the
>   gateway.
>
> The design, invariants, fault model and roadmap are in [docs/DESIGN.md](docs/DESIGN.md).
> This README contains no performance or bug-finding numbers yet. Each such number added later
> will be reproducible from `bench/` and measured against a baseline.

## What exists today

| Component | Where | Notes |
|---|---|---|
| Ledger core | `src/core/ledger.*` | Double-entry accounts and transfers. Idempotency keys: a retry returns the original result, and reusing a key with other parameters is rejected. Overflow-checked `int64` money. Timestamps stay strictly increasing when the wall clock jumps. A pure state machine: no clock, randomness or I/O. |
| Invariant checker | `src/core/invariants.*` | Full audit of I1–I5: conservation, balances match history, no unintended negative balance, one key ⇒ at most one effect, well-formed transfer log. |
| Durable ledger | `src/storage/durable_ledger.*` | Wraps the core with a write-ahead log of commands and snapshots. Group commit, with replies released only after sync. Recovery tells a torn tail (truncated) from damaged synced data (fail-stop), and checks that replay reproduces each logged effect. A failed sync is fatal, never retried. See DESIGN §6. |
| WAL and snapshot formats | `src/storage/{wal,snapshot,crc32c}.*` | CRC32C-checked records and snapshots, encoded field by field. Snapshots are byte-for-byte deterministic. |
| Environment interfaces | `src/env/{clock,random,disk,network}.h` | The only door to the outside world. Each header states what the simulator is allowed to do to callers. |
| Production implementations | `src/env/system_*` | `SystemClock`, `os_entropy_seed()`. `SystemDisk` and `SystemNetwork` are planned for Week 3. |
| Simulated implementations | `src/sim/` | `SimClock` (wall-clock jumps). `SimDisk`, which simulates: power loss (writes lost, kept, torn per 512-byte sector, or zero-filled); process crash (page cache survives); crash after the n-th operation; I/O errors, including a failed sync that drops dirty data; bit rot. `SimNetwork` is planned. |
| PRNG | `src/env/random.*` | xoshiro256** plus integer-only `uniform`, `range` and `chance`. A golden test pins the output stream. |
| Determinism lint | `tools/check_determinism.py` | Runs as a test. Bans clocks, `rand`, threads, file and socket I/O and `getenv` outside `src/env/system_*`, and enforces layering (`core` → nothing; `storage` never sees `sim`). |
| Mutation check | `tools/mutation_check.py` | Applies realistic bugs one at a time and confirms that some test fails for each. |

**Tests** (`tests/`, GoogleTest):

- **Crash harness**:
  - It crashes the durable ledger at *every* mutating disk operation of 12 seeded workloads,
    with both power loss and process crash, and sometimes crashes again during recovery.
  - After each recovery it checks:
    - the invariants;
    - that nothing acknowledged was lost (D1);
    - that the state is a prefix of the command history (D2);
    - that retries and the rest of the workload converge to the reference state.
  - In total: 836 crash points and 3,344 cases (DESIGN §6.7).
- **Storage unit tests**:
  - every single-bit flip and every truncation of a WAL record or snapshot is rejected;
  - recovery edge cases: torn tail, damaged synced record, missing segments, a snapshot that
    breaks invariants, replay divergence, I/O errors;
  - `SimDisk` semantics.
- **Ledger core**:
  - unit tests;
  - tests that corrupt a ledger state on purpose, to prove each invariant check fires;
  - a randomized differential test against an independent reference model, 200 seeds × 400
    steps, with a full audit after every step.
- **PRNG and `SimClock` tests.**

## Do the tests catch real bugs?

`tools/mutation_check.py` applies 14 realistic bugs one at a time:

- 6 in the ledger core, such as a missing insufficient-funds check or an unflagged replay;
- 8 in storage, such as acknowledging before `fsync`, not truncating a torn tail, or renaming a
  snapshot before syncing it.

For each bug, it rebuilds, runs the whole suite and restores the source.

**Result: all 14 are caught.** Two storage bugs (a CRC that skips the record header, and a missing
check for damaged synced data) are caught only by targeted unit tests, not by the crash harness,
because the harness does not inject bit rot. The table, with the tests that catch each bug, is in
[DESIGN §6.8](docs/DESIGN.md).

```sh
cmake --preset dev && cmake --build --preset dev
python tools/mutation_check.py          # or: python tools/mutation_check.py S1 S3
```

## Build and test

Requirements:

- CMake ≥ 3.25 and Ninja;
- a C++20 compiler;
- Python 3, for the lint test and the mutation check;
- network access on the first configure, which downloads GoogleTest 1.17.0 (pinned by
  SHA-256).

```sh
cmake --preset dev          # Debug, warnings as errors
cmake --build --preset dev
ctest --preset dev
```

Tested so far only with GCC 16.1 (MSYS2 UCRT64) on Windows 11. The `asan` preset is for
Linux and macOS and has not been run yet.

### Replaying a failing seed

The randomized tests print the seed when they fail:

- the property test prints `seed=N (replay: LEDGER_SEED=N)`;
- the crash harness prints `workload seed=N crash after op k/T ...`.

To run only that seed:

```sh
LEDGER_SEED=17 ./build/dev/tests/ledger_tests --gtest_filter='LedgerProperty.*'
LEDGER_SEED=3  ./build/dev/tests/ledger_tests --gtest_filter='CrashTest.*'
```

```powershell
$env:LEDGER_SEED=17; .\build\dev\tests\ledger_tests.exe --gtest_filter='LedgerProperty.*'
```

## Layout

```
docs/DESIGN.md        design: goals, invariants, fault model, trade-offs, limitations
src/common/           LEDGER_ASSERT (always on, including release builds)
src/core/             ledger state machine + invariant checker      (depends on nothing)
src/env/              Clock/Random/Disk/Network interfaces; system_* = production
src/storage/          WAL, snapshots, recovery: DurableLedger         (core, env)
src/sim/              simulated implementations                      (env)
tests/                GoogleTest suites, mirroring src/
tools/                check_determinism.py, mutation_check.py
```

## Known limitations

The full list is in [DESIGN §13](docs/DESIGN.md). The ones that matter most today:

- **No real disk yet.** All durability results hold for `SimDisk` only.
- **Damage to the last synced WAL batch is truncated, not detected.** Nothing later in the log
  vouches for it, so recovery treats it as a torn write. A test pins this behaviour, so a fix
  will show up as a deliberate test change.
- **A single node.** Corruption of synced data is detected, but it cannot be repaired.
