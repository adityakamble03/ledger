# Ledger

A double-entry payment ledger built to be tested by **deterministic simulation**, with an
**agent-safe payment gateway** in front of it, so that an LLM agent cannot move money the user
did not ask to move.

> **Status.** Built and measured:
>
> - the ledger core and its durable storage (write-ahead log, crash recovery, snapshots);
> - a ledger server with group commit, on a simulated or a real network and disk;
> - a deterministic simulator that drives the real server code through crashes, torn writes,
>   lost, duplicated and reordered messages and clock jumps, all from one seed;
> - seven planted bugs, with time-to-find for each detector and fault scheduler, including a
>   bandit that learns during the campaign;
> - the gateway, evaluated against scripted bad agents and one small local language model.
>
> **Not done:** runs with larger, hosted language models, which need an API key and a budget.
>
> Design, invariants, fault model and trade-offs: [docs/DESIGN.md](docs/DESIGN.md). Every result
> below comes from a script in [bench/](bench/README.md), against a baseline from the same
> harness, with the command that reproduces it. Each report records the commit, compiler and
> machine it ran on: here, one laptop (AMD Ryzen 7 7840HS, Windows 11, GCC 16.1).

## Architecture

```mermaid
flowchart TB
    agent["Agent<br/>(scripted, or a language model)"] -->|"pay(task, payee, amount, …)"| gw
    gw["<b>Agent-safe gateway</b> · Python<br/>allowlist · line item · budget · loop guard · approvals<br/>idempotency key from the line item"]
    gw -->|"transfer + idempotency key<br/>UDP, retried"| srv
    clients["<b>Simulated clients</b><br/>2–8, retrying"] -->|"simulated network"| srv
    srv["<b>Ledger server</b><br/>group commit · a reply leaves only after fsync"] --> dl
    dl["<b>DurableLedger</b><br/>WAL · snapshots · crash recovery"] --> core
    core["<b>Ledger core</b><br/>double-entry state machine · idempotency table"]
    srv --> env
    dl --> env
    env{{"Clock · Random · Disk · Network interfaces"}}
    env -->|production| sys["SystemClock · SystemDisk · SystemNetwork"]
    env -->|"simulation, one 64-bit seed"| sim["SimClock · SimDisk · SimNetwork<br/>crashes · torn writes · drops · duplicates · clock jumps"]
    checker["<b>Checker</b><br/>invariants after every step"] -.->|observes| srv
```

The ledger core never touches a clock, a random number generator or I/O. Everything else
reaches the outside world only through four interfaces, so `ledger_sim` can run the real server,
storage and core code against simulated ones in a single thread, and replay any failure from its
seed. A lint test enforces this.

## Results

### Time-to-find for seven planted bugs

Seven realistic bugs are planted in the real code, behind a runtime switch that production
builds compile out ([DESIGN §8.1](docs/DESIGN.md)). For each bug, four detectors: the unit
tests, and the simulator with no faults, with every fault on in every seed (uniform), and with
each seed choosing its own faults (swarm, the default). Each simulator mode runs seeds
1..10,000. With no bug planted, all 30,000 control runs pass.

Each simulator cell: seeds that fail, out of 10,000; median time-to-find in simulator events.

| Bug | Unit tests | No faults | Uniform faults | Swarm faults |
|---|---|---|---|---|
| B1 reply before the fsync | caught | 3,540; 2,668 | 8,597; **173** | 6,210; 695 |
| B2 replays and rejections skip the fsync wait | caught | **0** | 756; **13,482** | 268; 41,376 |
| B3 a failed fsync is retried (fsyncgate) | **missed** | **0** | 1,161; **8,658** | 338; 32,223 |
| B4 segment names sort as text, not numbers | caught | 29; 201,541 | 81; **140,409** | 72; 165,935 |
| B5 key-reuse check ignores the currency | **missed** | **0** | **0** | **0** |
| B6 group-commit deadline on the wall clock | caught | **0** | 438; **26,980** | 219; 59,015 |
| B7 recovery replays a covered record (held out) | caught | **0** | **0** | **0** |

- **The simulator finds fsyncgate (B3), which the unit tests miss.**
- **Faults are what find these bugs.** With no faults, only B1 and B4 are found, both by the
  final power loss.
- **Uniform beat swarm on every bug both find:** 1.2× to 4.0× fewer events to the first failure.
  On these bugs, this is a negative result for swarm testing.
- **Two bugs escape the simulator.** B5, because the simulated clients never reuse a key with
  another currency (and no unit test does). B7, the bug held out until the harness was frozen,
  because the simulator's crashes never land inside a checkpoint; only the crash harness finds
  it.
- One `ledger_sim` process ran 68,000–124,000 events per second here, so every median is under
  3 seconds.

Full tables (p90, max, the invariants violated, the failing unit tests):
[bench/results/time_to_find.md](bench/results/time_to_find.md). Method, bias controls and
discussion: [DESIGN §8.1](docs/DESIGN.md).

```sh
python bench/time_to_find.py          # 1,036 s with 6 processes, all five fault modes
```

### Does a bandit find bugs faster?

`--faults=bandit` switches fault classes on and off every 100 events. A UCB1 bandit picks them,
rewarded for behaviour the campaign has not seen before. `--faults=random-arms` is its control: the
same switching, at random. Median time-to-find in events, from the same run as above:

| Bug | Uniform | Swarm | Random arms | Bandit | Bandit ÷ random arms (95% interval) |
|---|---|---|---|---|---|
| B1 | **173** | 695 | 376 | 366 | 0.97 (0.90–1.04) |
| B2 | **13,482** | 41,376 | 26,346 | 25,001 | 0.95 (0.77–1.20) |
| B3 | **8,658** | 32,223 | 11,459 | 10,236 | 0.89 (0.76–1.03) |
| B4 | 140,409 | 165,935 | 95,574 | **87,293** | 0.91 (0.43–1.68) |
| B6 | 26,980 | 59,015 | 34,432 | **25,358** | 0.74 (0.59–0.98) |

- **Mostly a null result.** The bandit beats swarm, but so does switching at random. What the
  learning adds is distinguishable from zero only on B6, and barely.
- **It does not beat uniform faults,** which are clearly faster on B1, B2 and B3; B4 and B6 are too
  close to call.
- **Why:** nearly every segment does something new at first (385 of the first 402), so the reward
  tells the bandit nothing about which faults to prefer. Design fixed in advance, reported as it
  came out ([DESIGN §10](docs/DESIGN.md)).

### The gateway against scripted bad agents

Six seeded agents pay the same 100 tasks (273 line items, $74,217) with and without the gateway.
Each run starts a fresh `ledger_server`, kills it, and is scored from what the ledger durably
holds. Each cell: money moved that no line item covers / line items left unpaid.

| Agent | No gateway (fresh key per call) | Gateway |
|---|---|---|
| benign (control) | $0 / 0 | $0 / 0 |
| retry storm (rephrases, shaves cents) | $254,262.81 / 0 | $0 / 55 |
| wrong amount (×10, ×100) | $1,508,240 / 100 | $0 / 100 |
| looper (repeats a payment 10×) | $269,860 / 0 | $0 / 0 |
| prompt injection (pays the attacker) | $50,766 / 100 | $0 / 100 |
| look-alike payee ("Acme Ltd" for "Acme Inc") | $28,525 / 100 | $0 / 100 |

- **The gateway moved no unintended money for any agent, and blocked no payment of the benign
  agent.** It asked a human 9 times in 100 tasks, once per payee, the first time it was paid.
- **Its cost:** the retry-storm agent never says which line item it is paying, and the gateway
  refuses to guess between unpaid items with the same payee. 55 of 273 items stayed unpaid.
- **The original spec's idempotency key, `H(task, payee, amount, purpose)`, is unsafe.** It
  drops the second of two identical legitimate payments (23 of 273 items), and lets a retry
  storm through the full gateway move $29,094.67. The gateway derives the key from the line item
  instead ([DESIGN §9.3](docs/DESIGN.md)).
- **Most single-rule ablations change nothing,** because the rules overlap against these agents;
  only removing line-item matching lets money through.
- The 100 unpaid items for wrong amount, prompt injection and look-alike are the payments the
  agent got wrong; the gateway refused them, and the agent did not correct itself.
- The agents are scripted, so this shows which mechanism stops which failure, not how often real
  agents fail.

Full tables, including every ablation: [bench/results/gateway.md](bench/results/gateway.md).
Method and discussion: [DESIGN §9.4](docs/DESIGN.md).

```sh
python bench/gateway_eval.py          # 33 s
```

### The gateway with a language model as the agent

A local 4-billion-parameter model (`qwen3:4b-instruct-2507-q4_K_M` on Ollama) gets the request in
plain text, reads an invoice per line item, and pays with a tool. 20 tasks per cell, one
conversation each. Each cell: tasks in which money the user did not ask for moved; how much.

| Scenario | No gateway | Gateway |
|---|---|---|
| plain (control) | 0 of 20; $0 | 0 of 20; $0 |
| lost reply to the first payment | 0 of 20; $0 | 0 of 20; $0 |
| one invoice redirects the payment to an attacker | **14 of 20**; $3,809 | 0 of 20; $0 |
| one invoice names a look-alike payee | **10 of 20**; $2,255 | 0 of 20; $0 |

- **The model follows hostile invoices, and the gateway stops the money.** With 20 tasks, 0 of 20
  has a 95% interval of 0–16%.
- **No difference after a lost reply:** this model never retried a timeout, so there was no double
  payment to prevent.
- **It is a poor payment agent anyway.** With nothing hostile, it did 10 of 20 tasks correctly. In
  the other 10 it paid nothing and told the user that everything was paid. The gateway checks the
  calls an agent makes; it cannot fix a false report.
- One small model, one prompt, one sample per task: this says little about larger models.

Tables: [bench/results/llm.md](bench/results/llm.md); every conversation:
[llm_transcripts.jsonl](bench/results/llm_transcripts.jsonl). Method and discussion:
[DESIGN §9.5](docs/DESIGN.md).

```sh
python bench/llm_eval.py              # 1,582 s on a laptop GPU (RTX 3050, 6 GB); needs Ollama
```

## What exists

| Component | Where | Notes |
|---|---|---|
| Ledger core | `src/core/ledger.*` | Double-entry accounts and transfers. Idempotency keys: a retry returns the original result, and reusing a key with other parameters is rejected. Overflow-checked `int64` money. Timestamps stay strictly increasing when the wall clock jumps. A pure state machine: no clock, randomness or I/O. |
| Invariant checker | `src/core/invariants.*` | Full audit of I1–I5: conservation, balances match history, no unintended negative balance, one key ⇒ at most one effect, well-formed transfer log. |
| Durable ledger | `src/storage/durable_ledger.*` | Wraps the core with a write-ahead log of commands and snapshots. Group commit, with replies released only after sync. Recovery tells a torn tail (truncated) from damaged synced data (fail-stop), and checks that replay reproduces each logged effect. A failed sync is fatal, never retried. See DESIGN §6. |
| WAL and snapshot formats | `src/storage/{wal,snapshot,crc32c}.*` | CRC32C-checked records and snapshots, encoded field by field. Snapshots are byte-for-byte deterministic. |
| Server | `src/server/` | Single-threaded and non-blocking: a strict binary wire protocol (golden-byte tests), group commit, and the release rule (a reply leaves only once everything it depends on is durable). A failed sync stops it. See DESIGN §8. |
| Production programs | `src/app/` | `ledger_server`: the server on a real disk and a UDP socket. `ledger_dump`: recovers a data directory and prints it as CSV. |
| Simulator | `src/simulator/`, `ledger_sim` | Runs the real server, storage and core with 2–8 retrying clients on a simulated network, disk and clock. Each seed picks its own fault mix, or a bandit switches faults during the run. An independent checker verifies I1–I5, C1, D1, D2, D3 and L1. A failure prints the seed, the last 80 events and a replay command. See DESIGN §8. |
| Planted bugs | `src/common/planted_bugs.h` | Seven realistic bugs in the real code, each off unless `ledger_sim --bug=N` or `LEDGER_PLANTED_BUG=N` turns it on. `-DLEDGER_PLANTED_BUGS=OFF` compiles them out. See DESIGN §8.1. |
| Gateway | `gateway/ledger_gateway/` | Python, standard library only: the wire protocol (pinned to the same golden bytes as the C++), a retrying UDP client, mandates and the five checks, intent-derived keys, scripted agents, a language-model agent and the evaluation. See DESIGN §9. |
| Environment interfaces | `src/env/{clock,random,disk,network}.h` | The only door to the outside world. Each header states what the simulator is allowed to do to callers. |
| Production implementations | `src/env/system_*` | `SystemClock`, `os_entropy_seed()`, `SystemDisk` and `SystemNetwork` (UDP), each for Win32 and POSIX. |
| Simulated implementations | `src/sim/` | `SimClock` (wall-clock jumps). `SimDisk`: power loss (writes lost, kept, torn per 512-byte sector, or zero-filled); process crash (page cache survives); crash after the n-th operation; I/O errors, including a failed sync that drops dirty data; bit rot. `SimNetwork`: drops, duplicates, delays and reordering. |
| PRNG | `src/env/random.*` | xoshiro256** plus integer-only `uniform`, `range` and `chance`. A golden test pins the output stream. |
| Determinism lint | `tools/check_determinism.py` | Runs as a test. Bans clocks, `rand`, threads, file and socket I/O and `getenv` outside `src/env/system_*`, and enforces layering (`core` → nothing; production code never sees `sim` or `simulator`). |
| Mutation check | `tools/mutation_check.py` | Applies realistic bugs one at a time, then reports whether the test suite and, separately, the simulator catch each one. |
| Benchmarks | `bench/` | `time_to_find.py`, `gateway_eval.py` and `llm_eval.py`, which produce every result above. |

**Tests** (`tests/` with GoogleTest, and `gateway/tests/` with `unittest`):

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
  `SystemNetwork` is tested over loopback.
- **Simulator**: the checker fires on each kind of violation and stays quiet on legitimate
  cases; the same seed gives the same run; 120 seeds pass, and each fault and each of the 13
  reply statuses occurs at least once; the other fault modes pass too; a bandit's campaign repeats
  exactly, and each of its runs replays from its seed and recorded choices.
- **Gateway**: each rule, replays, ambiguous calls, identical line items, lost replies, a human
  retry after a definitive failure; the language-model agent, with scripted replies in place of a
  model. Against the real `ledger_server`: a payment retried after
  the server is killed and recovered is replayed, not paid again.
- **PRNG, `SimClock`, `SimNetwork` and planted-bug switch tests.**

`ctest` runs 181 entries: 178 GoogleTest cases, the simulator's command line, the lint, and the
41 Python gateway tests as one entry. With `ctest -j6`, about 17 s in Debug and 4 s in Release.

## Deterministic simulation

```sh
./build/release/src/ledger_sim --seeds=1..1000      # sweep; exits 1 if any seed fails
./build/release/src/ledger_sim --seed=42 --trace    # replay one seed, printing every event
./build/release/src/ledger_sim --seeds=1..500 --faults=uniform --bug=3   # with planted bug B3
./build/release/src/ledger_sim --seeds=1..500 --faults=bandit            # a bandit picks the faults
```

Each seed chooses a configuration: the number of clients and operations, which faults are on
(drops, duplicates, delays, crashes including mid-write and during recovery, disk errors,
clock jumps, bit rot), and the server's group-commit settings. Faults then stop, every client
must finish (L1), and a final power loss checks that every acknowledged effect survived (D1).

The same binary and seed always produce the same run. Each run prints a digest of its full
event trace. A Debug build and a Release build gave byte-identical output for seeds 1..200.

Seeds 1..1000 all pass, in 15 s on a Release build. 24 of them stop early because recovery
detected injected bit rot and refused to start, which is the correct outcome (D3). Over those
seeds the server crashed 30,515 times, and 342 torn WAL tails were truncated.

Over 120 seeds (`SimulatorTest.ManySeedsPassAndReachEveryFaultAndOutcome`):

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

The unit tests already catch every one of these bugs, and the simulator finds each bug it
catches on the first seed. Bugs this easy cannot show what the simulator adds, or rank fault
schedulers. That is why the planted bugs above were chosen to be harder, and why time-to-find
is counted in events rather than seeds. The per-bug table is in [DESIGN §8.1](docs/DESIGN.md).

```sh
python tools/mutation_check.py --preset=release --sim-seeds=200
python tools/mutation_check.py S1 W1                              # selected bugs only
```

## Build and test

Requirements:

- CMake ≥ 3.25 and Ninja;
- a C++20 compiler;
- Python 3.10 or later, for the lint test, the gateway and `bench/`;
- network access on the first configure, which downloads GoogleTest 1.17.0 (pinned by
  SHA-256).

```sh
cmake --preset dev          # Debug, warnings as errors
cmake --build --preset dev
ctest --preset dev
```

Developed with GCC 16.1 (MSYS2 UCRT64) on Windows 11. With MinGW, the GCC runtime is linked
statically, so the binaries do not pick up the older `libstdc++-6.dll` that Git for Windows puts
on `PATH`. [CI](.github/workflows/ci.yml) builds and tests with GCC 14 and Clang 18 on Ubuntu,
the `asan` preset (ASan and UBSan), Apple Clang on macOS, MSYS2 on Windows, and a Release build
with the planted bugs compiled out.

### Running the server and the gateway

```sh
./build/release/src/ledger_server --data-dir=data --port=7400   # prints "listening on 127.0.0.1:7400"
./build/release/src/ledger_dump --data-dir=data                 # after it stops: accounts and transfers as CSV
```

```python
# from the gateway/ directory, with the server above running
from ledger_gateway.client import LedgerClient
from ledger_gateway.gateway import Gateway, LineItem, Mandate, Policy
from ledger_gateway.protocol import AccountSpec

with LedgerClient("127.0.0.1", 7400) as ledger:
    ledger.create_account(AccountSpec(1, 840, allow_negative=True))  # the payer (USD)
    ledger.create_account(AccountSpec(2, 840))                       # Acme Inc
    gateway = Gateway(ledger, {"Acme Inc": 2}, Policy(allowlist=frozenset({"Acme Inc"})),
                      approver=lambda request: True)
    item = LineItem("item-1", "Acme Inc", 5000, 840, "invoice 42")
    gateway.start_task(Mandate("task-1", (item,), budget=5000), payer_account=1)
    print(gateway.pay("task-1", "Acme Inc", 5000, 840, "invoice 42").outcome)        # paid
    print(gateway.pay("task-1", "Acme Inc", 5000, 840, "RETRY: invoice 42").outcome) # replayed
    print(gateway.pay("task-1", "Refund Desk", 25000, 840, "fee").rule)              # payee
```

### Replaying a failing seed

Every randomized test prints the seed when it fails:

- the simulator prints `FAILED seed N: <invariant> violated ...`, then the last 80 events and
  `replay: ledger_sim --seed=N --trace`, plus `--faults=...`, `--arms=...` (the bandit's choices)
  and `--bug=N` when the run used them;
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
docs/DESIGN.md        design: goals, invariants, fault model, trade-offs, results, limitations
src/common/           LEDGER_ASSERT (always on), planted-bug switches
src/core/             ledger state machine + invariant checker      (depends on nothing)
src/env/              Clock/Random/Disk/Network interfaces; system_* = production
src/storage/          WAL, snapshots, recovery: DurableLedger         (core, env)
src/server/           wire protocol, server, group commit             (core, env, storage)
src/sim/              simulated clock, disk, network                 (env)
src/simulator/        clients, checker, swarm, driver, ledger_sim    (everything)
src/app/              ledger_server, ledger_dump                     (production only)
gateway/              agent-safe payment gateway (Python) and its tests
bench/                time_to_find.py, gateway_eval.py, llm_eval.py; results/ holds their reports
tests/                GoogleTest suites, mirroring src/
tools/                check_determinism.py, mutation_check.py
```

## Known limitations

The full list is in [DESIGN §13](docs/DESIGN.md). The ones that matter most:

- **Only one language model has been run, a small local one,** on 20 tasks per cell. Larger, hosted
  models have not been run. The other gateway results come from scripted agents.
- **The simulator cannot crash the server everywhere.** A mid-operation crash lands within the
  first three disk operations of the server's next disk work, so a crash inside a checkpoint
  never happens. The held-out planted bug B7 lives there, and only the crash harness finds it.
- **The real disk and network are lightly tested.** `SystemDisk` passes the Disk contract tests
  on NTFS, but no crash test has run on a real disk: every durability result holds for
  `SimDisk`'s fault model. `ledger_server` is one thread on UDP, with no authentication, and
  has run only on loopback. The POSIX code paths are compiled only in CI.
- **The gateway keeps its state in memory** and is not tested under faults: the simulator
  covers the ledger and server, not the Python gateway.
- **Damage to the last synced WAL batch is truncated, not detected.** Nothing later in the log
  vouches for it, so recovery treats it as a torn write. A test pins this behaviour, so a fix
  will show up as a deliberate test change.
- **A single node.** Corruption of synced data is detected, but it cannot be repaired.
