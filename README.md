# Ledger

A double-entry payment ledger built to be tested by **deterministic simulation**, with an
**agent-safe payment gateway** in front of it.

> **Status: in progress.**
>
> - **Built:**
>   - the ledger core and its durable storage (write-ahead log, crash recovery, snapshots);
>   - a ledger server with group commit;
>   - a deterministic simulator that runs the server against simulated clients, network, disk
>     and clock, all from one seed;
>   - the production disk.
> - **Not built yet:** the production network and the gateway. Planted bugs and the
>   time-to-find harness come next.
>
> The design, invariants, fault model and roadmap are in [docs/DESIGN.md](docs/DESIGN.md).
> The counts below are deterministic (same binary and seed, same count) and come with the
> command that reproduces them. Times are a rough guide, from one machine (Windows 11,
> GCC 16.1). There are no performance claims yet; those will come from `bench/`, against a
> baseline.

## What exists today

| Component | Where | Notes |
|---|---|---|
| Ledger core | `src/core/ledger.*` | Double-entry accounts and transfers. Idempotency keys: a retry returns the original result, and reusing a key with other parameters is rejected. Overflow-checked `int64` money. Timestamps stay strictly increasing when the wall clock jumps. A pure state machine: no clock, randomness or I/O. |
| Invariant checker | `src/core/invariants.*` | Full audit of I1–I5: conservation, balances match history, no unintended negative balance, one key ⇒ at most one effect, well-formed transfer log. |
| Durable ledger | `src/storage/durable_ledger.*` | Wraps the core with a write-ahead log of commands and snapshots. Group commit, with replies released only after sync. Recovery tells a torn tail (truncated) from damaged synced data (fail-stop), and checks that replay reproduces each logged effect. A failed sync is fatal, never retried. See DESIGN §6. |
| WAL and snapshot formats | `src/storage/{wal,snapshot,crc32c}.*` | CRC32C-checked records and snapshots, encoded field by field. Snapshots are byte-for-byte deterministic. |
| Server | `src/server/` | A single-threaded, non-blocking server: a strict binary wire protocol (golden-byte tests), group commit, and the release rule (a reply leaves only once everything it depends on is durable). A failed sync stops it. See DESIGN §8. |
| Simulator | `src/simulator/`, `ledger_sim` | Runs the real server, storage and core with 2–8 retrying clients on a simulated network, disk and clock. Each seed picks its own fault mix. An independent checker verifies I1–I5, C1, D1, D2, D3 and L1. A failure prints the seed, the last 80 events and a replay command. See DESIGN §8. |
| Environment interfaces | `src/env/{clock,random,disk,network}.h` | The only door to the outside world. Each header states what the simulator is allowed to do to callers. |
| Production implementations | `src/env/system_*` | `SystemClock`, `os_entropy_seed()`, and `SystemDisk` (Win32 and POSIX; only Win32 has been built and run). `SystemNetwork` is planned, with the gateway. |
| Simulated implementations | `src/sim/` | `SimClock` (wall-clock jumps). `SimDisk`, which simulates: power loss (writes lost, kept, torn per 512-byte sector, or zero-filled); process crash (page cache survives); crash after the n-th operation; I/O errors, including a failed sync that drops dirty data; bit rot. `SimNetwork`: drops, duplicates, delays and reordering. |
| PRNG | `src/env/random.*` | xoshiro256** plus integer-only `uniform`, `range` and `chance`. A golden test pins the output stream. |
| Determinism lint | `tools/check_determinism.py` | Runs as a test. Bans clocks, `rand`, threads, file and socket I/O and `getenv` outside `src/env/system_*`, and enforces layering (`core` → nothing; production code never sees `sim` or `simulator`). |
| Mutation check | `tools/mutation_check.py` | Applies realistic bugs one at a time, then reports whether the test suite and, separately, the simulator catch each one. |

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
- **Server**: wire-format golden bytes and strict decoding; group commit; the release rule for
  replays and rejections; fail-stop on a failed sync; a retry after power loss gets the original
  result.
- **Disk contract tests**, run against both `SystemDisk` (a real temporary directory) and
  `SimDisk`, plus a recovery round trip and a hand-made torn tail on a real file.
- **Simulator**: the checker fires on each kind of violation and stays quiet on legitimate
  cases; the same seed gives the same run; 120 seeds pass, and each fault and each of the 13
  reply statuses occurs at least once.
- **PRNG, `SimClock` and `SimNetwork` tests.**

156 tests in total (`ctest`): about 33 s in Debug and 10 s in Release.

## Deterministic simulation

```sh
./build/release/src/ledger_sim --seeds=1..1000      # sweep; exits 1 if any seed fails
./build/release/src/ledger_sim --seed=42 --trace    # replay one seed, printing every event
```

Each seed chooses a configuration: the number of clients and operations, which faults are on
(drops, duplicates, delays, crashes including mid-write and during recovery, disk errors,
clock jumps, bit rot), and the server's group-commit settings. Faults then stop, every client
must finish (L1), and a final power loss checks that every acknowledged effect survived (D1).

The same binary and seed always produce the same run. Each run prints a digest of its full
event trace. A Debug build and a Release build gave byte-identical output for seeds 1..200.

Seeds 1..1000 all pass, in 17 s on a Release build. 24 of them stop early because recovery
detected injected bit rot and refused to start, which is the correct outcome (D3). Over those
seeds the server crashed 30,515 times, and 342 torn WAL tails were truncated.

Over 120 seeds (`SimulatorTest.ManySeedsPassAndReachEveryFaultAndOutcome`, about 16 s in
Debug):

- 53,579 client operations and 11,948 retries;
- 4,885 server crashes, 2,184 of them in the middle of a disk operation;
- 55 torn WAL tails truncated;
- 36,847 acknowledged effects verified present after a recovery.

## Do the tests catch real bugs?

`tools/mutation_check.py` applies 16 realistic bugs one at a time:

- 6 in the ledger core, such as a missing insufficient-funds check or an unflagged replay;
- 8 in storage, such as acknowledging before `fsync`, not truncating a torn tail, or renaming a
  snapshot before syncing it;
- 2 in the server, such as replying before the group commit.

For each bug it rebuilds, runs two independent detectors and restores the source. The first
detector is the test suite, without the simulator tests. The second is the simulator on seeds
1..200.

| | Caught | Missed |
|---|---|---|
| Test suite | 16 of 16 | none |
| Simulator, seeds 1..200 | 13 of 16, each on seed 1 | an off-by-one at the overflow boundary; two bugs that only bit rot in particular places exposes |

What this shows:

- The unit tests already catch every one of these bugs, so on these bugs the simulator adds
  nothing over the unit tests.
- The simulator finds each bug it catches on the first seed, so "seeds to find" cannot compare
  fault schedulers on these bugs.

The time-to-find harness will need harder planted bugs and a finer measure. The per-bug table is in
[DESIGN §8.1](docs/DESIGN.md).

```sh
cmake --preset release && cmake --build --preset release
python tools/mutation_check.py --preset=release --sim-seeds=200   # about 2.5 min
python tools/mutation_check.py S1 W1                              # selected bugs only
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

Tested so far only with GCC 16.1 (MSYS2 UCRT64) on Windows 11. With MinGW, the GCC runtime is
linked statically, so the binaries do not pick up the older `libstdc++-6.dll` that Git for
Windows puts on `PATH`. The `asan` preset is for Linux and macOS and has not been run yet.

### Replaying a failing seed

Every randomized test prints the seed when it fails:

- the simulator prints `FAILED seed N: <invariant> violated ...`, then the last 80 events and
  `replay: ledger_sim --seed=N --trace`;
- the property test prints `seed=N (replay: LEDGER_SEED=N)`;
- the crash harness prints `workload seed=N crash after op k/T ...`.

To run only that seed:

```sh
LEDGER_SEED=17 ./build/dev/tests/ledger_tests --gtest_filter='LedgerProperty.*'
LEDGER_SEED=3  ./build/dev/tests/ledger_tests --gtest_filter='CrashTest.*'
./build/dev/src/ledger_sim --seed=7 --trace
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
src/server/           wire protocol, server, group commit             (core, env, storage)
src/sim/              simulated clock, disk, network                 (env)
src/simulator/        clients, checker, swarm, driver, ledger_sim    (everything)
tests/                GoogleTest suites, mirroring src/
tools/                check_determinism.py, mutation_check.py
```

## Known limitations

The full list is in [DESIGN §13](docs/DESIGN.md). The ones that matter most today:

- **The real disk is lightly tested, and only on Windows.** `SystemDisk` passes the Disk
  contract tests on NTFS, but no crash test has run on a real disk. All durability results hold
  for `SimDisk`'s fault model.
- **No production network yet.** The server has run only inside the simulator.
- **Damage to the last synced WAL batch is truncated, not detected.** Nothing later in the log
  vouches for it, so recovery treats it as a torn write. A test pins this behaviour, so a fix
  will show up as a deliberate test change.
- **A single node.** Corruption of synced data is detected, but it cannot be repaired.
