# Payment Ledger with Deterministic Simulation Testing — Design

Status markers used throughout:

- **[implemented]**: exists in code and is covered by tests in `tests/`.
- **[planned]**: a design commitment that is not built yet. It may change, and any change will be recorded here.

This document contains **no performance numbers and no bug-finding rates**. It reports only the
size of the tests (for example, crash points explored) and pass/fail checks (for example,
mutants caught). Each comes from a deterministic test or script named next to it. A measured
number enters the README only when a script in `bench/` reproduces it and compares it against a
stated baseline (§12).

---

## 1. Problem and goals

Payment systems rarely fail on the happy path. They fail in the gaps:

- a client retries after a timeout, and the first attempt had actually succeeded;
- the process crashes between two writes;
- a disk acknowledges a write and later loses it;
- the wall clock steps backwards.

A newer gap is a caller that is an LLM agent: it retries blindly, makes up amounts, loops,
and can be talked into paying someone by text hidden in a document.

| # | Goal |
|---|------|
| G1 | A double-entry ledger whose invariants (§5) hold under crashes, torn writes, dropped, duplicated or reordered messages, and clock jumps. |
| G2 | A deterministic simulator that drives the real ledger code through those faults, checks every invariant after every step, and replays any failure exactly from one 64-bit seed. |
| G3 | An agent-safe payment gateway that stops a misbehaving agent from moving money the user did not ask to move, without blocking the payments the user did ask for. |
| G4 | Honest measurement: each claim comes with a reproducible script, a baseline and a distribution, not a single run. |

## 2. Non-goals

- **Replication or consensus.** There is a single ledger node, which has two consequences: no
  availability while it is down, and corruption of already-synced data is *detected* but not
  *repaired* (§6, §13).
- **Parallel execution.** The state machine applies commands one at a time. Throughput will be
  reported but not optimized.
- **Real payment rails, card networks, FX.** Currencies are never converted.
- **Multi-leg (linked) transfers, two-phase authorize/capture, reversals.** A reversal is
  modelled as an ordinary transfer in the opposite direction.
- **Authentication, authorization, multi-tenancy, encryption at rest.**
- **Byzantine faults.** Network payloads are assumed not to be corrupted or forged. Disk
  corruption *is* in scope and is detected by checksums.
- **Idempotency-key expiry.** Keys are kept forever (trade-off in §11).
- **Floating point** anywhere in money arithmetic or in simulation decisions.

## 3. Architecture

```
   scripted bad agents · LLM agents · simulated clients
                       │  "pay X"
                       ▼
        ┌──────────────────────────────┐
        │  Agent-safe gateway (Python) │  mandate match · budget · allowlist
        │          [planned]           │  intent-derived idempotency key · approval
        └──────────────┬───────────────┘
                       │  TransferRequest + idempotency key
                       ▼        over Network (unreliable)
        ┌──────────────────────────────┐
        │  Ledger server   [planned]   │  reads Clock for `now`, batches
        │  ┌────────────────────────┐  │  requests, group-commits, and
        │  │ DurableLedger          │  │  responds only after sync
        │  │ [implemented]          │  │
        │  │  WAL · snapshots ·     │  │
        │  │  recovery              │  │
        │  │  ┌──────────────────┐  │  │
        │  │  │ Ledger core      │  │  │
        │  │  │ (pure state      │  │  │
        │  │  │ machine) [impl.] │  │  │
        │  │  └──────────────────┘  │  │
        │  └────────────────────────┘  │
        └──────────────┬───────────────┘
                       │  Disk
                       ▼
  ┌───────────────────────────────────────────────────────────────┐
  │ Environment: Clock · Random · Disk · Network                  │
  │   production: src/env/system_*     simulation: src/sim/*      │
  └───────────────────────────────────────────────────────────────┘
```

Layering is enforced by the CMake target graph and by `tools/check_determinism.py`, which runs
as a test:

| Layer | Directory | May depend on | Status |
|---|---|---|---|
| common (assertions) | `src/common` | standard library only | implemented |
| ledger core | `src/core` | common; **never** `env/` or `sim/` | implemented |
| environment interfaces + production implementations | `src/env` | common; the OS only inside `system_*` files | `SystemClock` and `Xoshiro256` implemented. `SystemDisk` planned (Week 3). `Network` is an interface only. |
| simulated environment | `src/sim` | env | `SimClock` and `SimDisk` implemented; `SimNetwork` planned |
| storage (WAL, snapshots, recovery) | `src/storage` | core, env; **never** `sim/` | implemented (`DurableLedger`, §6) |
| server (request batching, group commit, replies) | `src/server` | core, env, storage | planned |
| simulator driver | `src/sim` | everything | planned |
| gateway | `gateway/` (Python) | ledger server | planned |

## 4. Ledger data model [implemented]

**Money** is an `int64` count of minor units (cents for USD). A transfer amount must be
`> 0`. Every addition is overflow-checked, so the largest representable total is about
9.2 × 10^16 USD.

**Currency** is an ISO 4217 numeric code (USD = 840). A transfer names its currency
explicitly, and it must equal the currency of both accounts. An amount without a currency is
ambiguous (100 of what?), and that ambiguity is exactly the mistake an agent makes.

**Account**: `{id, currency, allow_negative, debits, credits}`.

- `id` is chosen by the client and must be non-zero. This makes account creation naturally
  idempotent (§4.2).
- `debits` and `credits` are lifetime totals that only ever increase. The balance is derived as
  `credits − debits`.
- Storing the two totals rather than one balance makes money-in and money-out separately
  auditable and makes overflow detection exact. TigerBeetle uses the same representation
  (`debits_posted`, `credits_posted`).
- `allow_negative` marks accounts that model the outside world, such as a bank settlement
  account. Money enters the system only by being debited from such an account. Every other
  account must stay `≥ 0`.

**Transfer**: `{id, key, debit_account, credit_account, amount, currency, timestamp}`. Money
moves *from* the debit account *to* the credit account.

- `id` is assigned by the ledger and is dense: 1, 2, 3, …
- Because conservation holds (I1), the funding accounts' negative balances always equal the
  money held by everyone else, per currency.

### 4.1 Transfer processing order

The checks run in a fixed, documented order. The *recorded* column says whether the result is
stored under the idempotency key.

| Step | Check | Result | Recorded |
|---|---|---|---|
| 1 | key is zero | `kMissingIdempotencyKey` | no |
| 2 | an account id is zero | `kInvalidAccountId` | no |
| 3 | debit == credit | `kSameAccount` | no |
| 4 | amount ≤ 0 | `kInvalidAmount` | no |
| 5 | currency not in 1..999 | `kInvalidCurrency` | no |
| 6 | key seen before, same parameters | the stored result, with `replayed = true` | (already) |
| 6 | key seen before, different parameters | `kIdempotencyKeyReused`; no effect | no |
| 7 | an account does not exist | `kAccountNotFound` | yes |
| 8 | an account's currency ≠ request currency | `kCurrencyMismatch` | yes |
| 9 | debit account is not `allow_negative` and balance < amount | `kInsufficientFunds` | yes |
| 10 | a total would exceed `INT64_MAX` | `kOverflow` | yes |
| 11 | apply the transfer | `kOk` + transfer id | yes |

**Why steps 1–5 are not recorded.** Their results depend only on the request, so running them
again always gives the same answer. Storing them would let any caller fill the table with
garbage.

**Why steps 7–10 are recorded.** Their results depend on ledger state, so the *first* answer is
stored. A retry gets the original result even if the state has changed since; for example, a
transfer that failed with insufficient funds keeps failing after the account is funded. To try
again, the client uses a new key.

These semantics follow Stripe's published API behaviour (docs.stripe.com/api/idempotent_requests):

- results are cached once execution begins, including errors;
- requests that fail validation are not cached;
- reusing a key with different parameters is an error;
- a replayed response is flagged (`Idempotent-Replayed: true`), which here is the `replayed`
  field.

**Timestamps.** The caller passes its wall-clock reading `now`, and the ledger assigns
`max(now, last_timestamp + 1)`. Transfer timestamps are therefore strictly increasing even if
the wall clock jumps backwards. A failed transfer uses neither an id nor a timestamp.

**Atomicity.** All checks run before any mutation. `transfer()` is `noexcept`, so an allocation
failure terminates the process instead of leaving a half-applied transfer. Recovery from the
WAL (§6) already has to handle a crash at any point, so this adds no new failure mode.

### 4.2 Account creation

| Case | Result |
|---|---|
| id is 0 / currency invalid | `kInvalidAccountId` / `kInvalidCurrency` |
| id exists with the **same** currency and flags | `kAccountExists`: a retry, safe to treat as success |
| id exists with **different** fields | `kAccountIdConflict` |
| otherwise | `kOk` |

## 5. Invariants

### 5.1 Ledger-state invariants [implemented]

`check_invariants(const LedgerState&)` is a full O(accounts + transfers + keys) audit. It is a
free function over plain data, for two reasons: tests can build deliberately corrupted states
to prove that each check fires, and the simulator can audit the state without trusting
`Ledger`'s own bookkeeping.

| ID | Invariant | Precisely |
|---|---|---|
| I1 | **Money is conserved** | For each currency, Σ credits = Σ debits over its accounts. Equivalently, the balances sum to zero. The sums use a 128-bit accumulator so the check cannot itself overflow. |
| I2 | **Balances match history** | Each account's `debits` and `credits` equal the sums over the transfers that name it. A balance is a cache of the transfer log, never an independent source of truth. |
| I3 | **No unintended negative balance** | Every account without `allow_negative` has `credits ≥ debits`. A step applies at most one transfer and the check runs after every step, so this covers every state the ledger can ever expose. |
| I4 | **One key ⇒ at most one effect** | Every transfer has exactly one idempotency record; that record is `kOk`, points back to the transfer, and has equal parameters. Every `kOk` record points to a transfer carrying its key. Every other record is a *recorded* status and points to no transfer. |
| I5 | **Transfer log is well-formed** | Ids are dense 1..n, and timestamps are strictly increasing. `last_timestamp` matches the last transfer. Each transfer has amount > 0, two distinct existing accounts, and the currency of both. |

### 5.2 System invariants

| ID | Invariant | Status |
|---|---|---|
| D1 | **Acknowledged ⇒ durable.** A transfer acknowledged to a client as `kOk` is present after every later crash and recovery. | Checked at the storage layer by the crash harness (§6.7). End-to-end checking through the network is planned (§8). |
| D2 | **Recovery is prefix-consistent.** After recovery, the state equals the replay of some prefix of the logged commands, and that prefix contains every acknowledged command. | Same as D1. |
| D3 | **Corruption is detected, never served.** If synced data is damaged, recovery refuses to start (fail-stop) rather than silently dropping or inventing transfers. | Implemented (§6.5), with one known gap that a test pins (§13). Covered by targeted bit-flip tests; the crash harness does not inject bit rot. |
| C1 | **Client-visible idempotency.** Every response a client receives for key *k* is identical, apart from the `replayed` flag. | Planned (simulator). |
| L1 | **Progress after faults stop.** Once fault injection is switched off and the network heals, every outstanding client request gets a response within a bounded number of steps. | Planned (simulator). |

### 5.3 Safety is not enough: the reference model [implemented]

A ledger that rejects every request satisfies I1–I5. The safety invariants are therefore paired
with an oracle that checks the ledger *does* what it should. `tests/core/ledger_property_test.cc`
contains a deliberately naive reference model: an independent transcription of §4.1 that shares
no code with `Ledger`. It predicts the exact result of every request (status, transfer id,
`replayed`) and every balance. The randomized test asserts that the ledger matches the model
exactly and that I1–I5 hold after every step. It runs on a seeded stream that includes:

- invalid requests;
- retries and key reuse with changed parameters;
- amounts near `INT64_MAX`;
- a wall clock that jumps backwards.

## 6. Durability [implemented, Week 2]

Code: `src/storage/` (`wal.*`, `snapshot.*`, `durable_ledger.*`, `crc32c.*`). `DurableLedger`
wraps the in-memory `Ledger` with a write-ahead log and snapshots, on top of the `Disk`
interface. It does no batching or networking itself; the server (Week 3) decides when to commit.

### 6.1 What is logged

The WAL records *commands*: `create_account(spec)` and `transfer(request, now)`, where `now` is
the clock reading the ledger was given. Recovery replays them through the same `Ledger` code. The
core is deterministic, so replay rebuilds balances, transfer ids, timestamps and the idempotency
table, including recorded failures, exactly.

Only commands that **changed state** are logged:

- `create_account` returning `kOk`;
- `transfer` whose result is a recorded status (§4.1 steps 7–11) and is not a replay.

Stateless rejections, replays and `kAccountExists` change nothing, so logging them would only
grow the log. A check comes with this choice: during replay, every logged command must change
state again. If one does not (for example, because its key is already in the snapshot's
idempotency table), the log and the snapshot disagree, and recovery stops with `kCorrupt`.

### 6.2 Record format

Little-endian, encoded field by field, never a `memcpy` of a struct:

```
| magic u32 | payload_len u32 | lsn u64 | durable_lsn u64 | payload [payload_len] | crc32c u32 |
   "LWAL"       ≤ 1024                       < lsn
              crc32c (Castagnoli) covers every byte before it, header included
```

- `lsn` runs 1, 2, 3, … and must equal the previous record's LSN + 1, across segment boundaries
  too.
- `durable_lsn` is the highest LSN that was already synced when this record was appended. It
  lets recovery tell a torn tail from damaged synced data (§6.5).
- The payload is a tag byte (1 = create account, 2 = transfer) followed by fixed-width fields.
- A record is accepted only if the magic, the length bound, the CRC and the payload decoding all
  check out, and `durable_lsn < lsn`.
- The CRC covers the header too, so a damaged length, LSN or `durable_lsn` is rejected instead
  of steering the parser. Mutant S2 (§6.8) removes this.

### 6.3 Files

| Name | Contents |
|---|---|
| `wal-<first LSN, 20 digits>` | A segment of consecutive records. Zero padding makes name order equal LSN order. Only the last segment receives appends. |
| `snapshot` | The ledger state after LSN `covered_lsn` (§6.6). |
| `snapshot.tmp` | Scratch space while a snapshot is written. Recovery ignores it. |

### 6.4 Commit protocol

1. `transfer()` and `create_account()` execute the command in memory. If it changed state, its
   record is encoded into a pending buffer. Nothing touches the disk yet.
2. `commit()` writes the whole pending buffer at the end of the active segment in one `write()`,
   then calls `sync()`, then sets `durable_lsn()` to `last_lsn()`. This is group commit: one
   sync makes the whole batch durable.
3. **Release rule.** A reply may be released once `durable_lsn() >= L`, where L is `last_lsn()`
   read immediately after the call returned. This applies even to replies that logged nothing.
   A retry that arrives while the original is still in the unsynced batch gets a replayed
   result, and releasing it before the sync would acknowledge something a crash can erase. The
   crash harness uses this rule to decide what counts as acknowledged; the server (Week 3) will
   use it for real replies, and will answer read queries the same way.

A crash before the sync can lose only unacknowledged commands. Commands in one batch may depend
on each other, but a sync makes a *prefix* of the log durable, so any surviving state is a
prefix (D2).

**A failed write or sync is fatal and never retried.** `DurableLedger` marks itself failed:
`commit()` returns `kIoError` from then on, and any further command fails an assertion. The
owner discards the object and recovers from disk. After an fsync error the kernel may already
have dropped the dirty pages, so a retry can falsely succeed. This is PostgreSQL's 2018
"fsyncgate", studied in Rebello et al., *Can Applications Recover from fsync Failures?* (USENIX
ATC 2020). `SimDisk` reproduces that behaviour (§7.2).

### 6.5 Recovery (`DurableLedger::open`)

1. **Snapshot.** If `snapshot` exists, verify its checksum and decode it, then run the full
   `check_invariants` audit on it. A snapshot with a valid checksum can still hold a bad state
   written by a bug, so recovery does not trust it unaudited.
2. **Segments.** Sort the segments by first LSN. Skip segments whose records the snapshot
   already covers; an interrupted checkpoint can leave them behind (§6.6). If the first segment
   needed starts after `covered_lsn + 1`, records are missing: `kCorrupt`.
3. **Replay** the records in order. Each must be intact and carry the expected LSN. Records at
   or below `covered_lsn` are skipped. Later ones are re-executed and must change state again
   (§6.1).
4. **The first unreadable record** ends the scan.
   - In a *sealed* segment (any but the last): `kCorrupt`. A segment is synced before its
     successor is created, so it cannot end in a torn write.
   - In the *last* segment, the bytes are either a torn tail (never synced, so never
     acknowledged) or damaged synced data. Recovery searches every later offset for an intact
     record with `lsn > expected` and `durable_lsn >= expected`. Such a record proves the
     unreadable one had been synced: `kCorrupt` (D3). If none exists, it is a torn tail:
     truncate the segment there, so that new records are not written after garbage.
5. **Sync everything kept** before accepting new work. After a process crash (as opposed to a
   power loss), recovery may have read bytes from the OS page cache that were never synced.
   Acknowledging a retry against them would break D1 at the next power loss.
6. **Cross-checks.** The log must reach `covered_lsn`, and no record may claim a `durable_lsn`
   beyond the log's last LSN. Either failure is `kCorrupt`.
7. If no segment exists, create `wal-<covered_lsn + 1>`. Then `sync_namespace()`.

The outcome is `kOk`, `kIoError` (try again) or `kCorrupt` (fail-stop; an operator must look),
with a message saying what is wrong and where.

**Why `durable_lsn`: a change from the Week 1 design.** Week 1 said: "if any valid record follows
the bad one, synced data was corrupted." That rule is wrong under group commit:

- One `write()` carries a whole batch of records.
- A power loss can keep a later sector of that write and lose an earlier one.
- The result is an intact record after a torn one, and nothing in the batch was ever
  acknowledged.

The old rule would therefore refuse to start after an ordinary crash. With `durable_lsn`, a later
record vouches for an earlier one only if it was appended after the earlier one was synced.

### 6.6 Checkpoints and snapshots

`checkpoint()` runs these steps:

1. `commit()`.
2. Encode the state with `covered_lsn = last_lsn()` and a CRC32C. Collections are written in
   sorted key order, so the same state always gives the same bytes. Write the result to
   `snapshot.tmp` and `sync()`.
3. `rename` `snapshot.tmp` to `snapshot`.
4. Create a new segment `wal-<last_lsn + 1>`, unless the active segment is still empty.
5. `sync_namespace()`. This one barrier makes the rename and the new segment durable together.
6. Remove the older segments, without a namespace sync. If a crash brings one back, recovery
   skips it (§6.5 step 2) and the next checkpoint removes it.

This order ensures no segment disappears before a durable snapshot covers its records.
Checkpoints are explicit calls; there is no automatic policy yet (§13).

### 6.7 Crash testing at every write and sync boundary

`tests/storage/crash_test.cc` tries every crash point instead of sampling some:

1. Generate a seeded workload. It contains account creation, new transfers (some of which fail
   with recorded errors), retries, commits at random points and occasional checkpoints. The
   plain in-memory `Ledger` computes the reference state after each command.
2. Run the workload once on a fresh `SimDisk` and count its mutating disk operations, T. These
   are writes, truncates, syncs, file creations, renames, removals and namespace syncs.
3. For every k in 0..T, two crash seeds, and both power loss and process crash:
   1. Run the workload on a disk that dies after k operations.
   2. Crash, then recover. Sometimes crash again in the middle of recovery and recover again.
   3. Check I1–I5. Check that the recovered state equals the reference after some prefix p of
      the commands, with acked ≤ p ≤ issued (D1 and D2).
   4. Retry every unacknowledged command, commit, lose power and recover. The state must equal
      the reference after all issued commands.
   5. Finish the workload, commit, lose power and recover. The state must equal the final
      reference.

The test counts how often each interesting path occurs and asserts that each occurs at least
once. With its 12 workload seeds it prints:

```
836 crash points, 3344 cases: torn tails truncated 62, unacked work recovered 1485,
unacked work lost 1367, recovered from snapshot 2511, crashed during recovery 1321
```

The torn-tail count was 4 before `SimDisk` modelled a lost file extension that survives as
zeros. Adding that fault made the path common. `LEDGER_SEED=<seed>` reruns one workload seed.

### 6.8 Do the tests catch real storage bugs?

`tools/mutation_check.py` takes realistic bugs one at a time. For each, it edits the source,
rebuilds, runs the whole suite and then restores the source. A mutant that no test fails
*survives* and marks a hole in the tests. The script also covers six ledger-core mutants
(L1–L6).

| Mutant | Bug | Crash harness catches it | Unit tests that catch it |
|---|---|---|---|
| S1 | `commit()` acknowledges without `sync()` | yes | `CheckpointWritesSnapshotAndDropsOldSegments` |
| S2 | WAL CRC does not cover the header | **no** | `WalTest.EverySingleBitFlipIsRejected` |
| S3 | Torn tail not truncated; new records appended after it | yes | `TornTailIsTruncatedAndLoggingContinues` |
| S4 | Snapshot renamed into place before it is synced | yes | `CheckpointWritesSnapshotAndDropsOldSegments` |
| S5 | Recovery does not sync what it read back | yes | `RecoverySyncsWhatItReadBackAfterAProcessCrash` |
| S6 | Checkpoint skips `sync_namespace()` | yes | `CheckpointWritesSnapshotAndDropsOldSegments` |
| S7 | Recorded failures not written to the WAL | yes | `OnlyStateChangingCommandsAreLogged` |
| S8 | Damaged synced record silently truncated (no `durable_lsn` check) | **no** | `DamagedSyncedRecordIsDetectedNotTruncated` |

All 14 mutants (S1–S8 and L1–L6) are caught. S2 and S8 are caught only by targeted unit tests,
because the crash harness never corrupts data at rest:

- S8 matters only when *synced* data is damaged, which a crash never does.
- A crash leaves each unsynced WAL byte as written, zero or absent. A header with zeroed bytes is
  rejected by the other checks (magic, LSN continuity, payload CRC) or is harmless, so the
  header coverage that S2 removes is never needed.

Only bit rot exercises these two bugs. It is planned for the Week 3 simulator's fault mix (§8).

## 7. Determinism

### 7.1 Rules

| # | Rule | How it is enforced |
|---|---|---|
| R1 | Time, randomness, disk and network go **only** through `Clock`, `Random`, `Disk` and `Network`. Real implementations live only in `src/env/system_*`. | `tools/check_determinism.py` (a ctest test) bans direct use elsewhere in `src/`. **[implemented]** |
| R2 | The ledger core never reads time; the caller passes `now`. | Same lint: `src/core` may not include `env/` or `sim/`. **[implemented]** |
| R3 | Single-threaded. Concurrency is simulated by interleaving events, never by threads. | The lint bans `std::thread`, `std::async`, sleeps. **[implemented]** |
| R4 | One 64-bit seed determines everything in a simulation run. | The simulator design (§8). **[planned]** |
| R5 | No implementation-defined randomness. `std::uniform_int_distribution` and friends produce different sequences across standard libraries, so they are banned. `Random::uniform` uses our own unbiased rejection sampling. | Lint plus a golden-output test that pins the PRNG stream. Changing it would break replay of every saved seed. **[implemented]** |
| R6 | No floating point in decisions. Probabilities are integer ratios (`chance(3, 100)`). | Code review; `Random` has no floating-point API. **[implemented]** |
| R7 | Iterating an unordered container must never affect output. Hash maps are used for lookup only; anything that iterates for output (violation reports, snapshots) sorts first. | Code review. **[implemented in the checker]** |

**Scope of the determinism claim:** same binary + same seed ⇒ same run. Determinism across
compilers and standard libraries is *not* claimed until it is tested.

### 7.2 Environment contracts

Each interface's header states what the simulated implementation is **allowed to do to the
caller**. Code above the interface must be correct under every behaviour the contract allows.

| Interface | Contract (summary) | Production | Simulation |
|---|---|---|---|
| `Clock` | `monotonic_ns()` never decreases. `realtime_ns()` may jump in either direction. | `SystemClock` [implemented] | `SimClock`: time moves only when the simulator advances it; realtime = monotonic + an offset that faults can step. [implemented] |
| `Random` | Integer-only helpers on top of `next_u64()`. | `Xoshiro256` seeded from `os_entropy_seed()` [implemented] | `Xoshiro256` seeded from the run seed [implemented] |
| `Disk` | A write is visible at once but is **not durable until `sync()`**. On a crash, each unsynced write is lost, kept, or torn at 512-byte sector granularity; if it extended the file, the new length may survive without the data, which then reads as zeros. After a process crash (no power loss), unsynced data may still be readable but is still not durable. Data at rest can rot. Any call may fail, and after a failed `sync()` what is durable is unknown. Create, rename and remove are atomic but durable only after `sync_namespace()`; after a crash, a *prefix* of the unsynced namespace operations survives. | `SystemDisk` planned (Week 3) | `SimDisk` [implemented], see below |
| `Network` | Unreliable datagrams: messages may be dropped, delayed, duplicated or reordered, but are never corrupted. `send()` never reports failure. A missing reply says nothing about whether the request executed. | planned | `SimNetwork` planned (Week 3) |

**`SimDisk`** (`src/sim/sim_disk.*`) keeps, for each file, its current bytes, its durable bytes and
the writes and truncates since the last sync. Everything it does to the caller is drawn from one
seeded `Random`:

| Fault | Behaviour |
|---|---|
| `power_loss()` | Each unsynced write is lost, kept, or torn (each 512-byte sector kept or not). A lost sector that had extended the file may leave the length behind, reading as zeros. Each unsynced truncate is lost or kept. The namespace reverts to its last `sync_namespace()` plus a random prefix of later create, rename and remove operations. |
| `process_crash()` | The page cache survives: unsynced data stays readable and stays not durable, so a later `power_loss()` can still lose it. |
| `die_after(n)` | After n more mutating operations, every call fails with `kIoError` until a crash. This is how the crash harness crashes at every write and sync boundary (§6.7). |
| Injected errors | `kIoError` on read, write or sync, each at an integer rate per call. A failed sync drops the file's dirty data with probability 1/2. This models a kernel that discards or cleans dirty pages after a writeback error (§6.4), so code that retries the sync and carries on loses data. |
| `flip_bit()` | Persistent bit rot in stored bytes. |

File handles opened before a crash are dead: using one fails a `LEDGER_ASSERT`, because it is a
bug in the test, not a fault to survive. A disabled fault draws no randomness, so turning one
fault off leaves every other random decision in a run unchanged.

`SystemDisk` and the `Network` implementations come in Week 3, alongside the server, which is
their first real user. Until then, nothing in this project has run against a real filesystem
(§13).

## 8. Simulation testing [planned, Weeks 3–4]

**Event loop.** A discrete-event simulator orders its queue by `(time, insertion sequence)`, so
ties break deterministically. Actors are K clients and 1 ledger server. Events are:

- a client issues a request;
- the network delivers a message;
- a server timer fires (the group-commit flush);
- a fault is injected.

**Clients** generate a workload: account creation; transfers, including contended accounts and
insufficient funds; and invalid requests. On timeout a client retries **with the same key**,
using exponential backoff with jitter drawn from `Random`. Each client records every response
(for C1) and every acknowledged success (for D1 and D2).

**Faults.** Each fault is gated by an integer probability per event:

| Fault | Injected by | Defense under test |
|---|---|---|
| Process crash or power loss at any event, including between WAL append and sync and between sync and reply | simulator, `SimDisk` | WAL, recovery |
| Unsynced writes lost, torn or zero-filled at crash | `SimDisk` [implemented] | CRC, `durable_lsn`, torn-tail truncation |
| Bit rot in stored data | `SimDisk` [implemented] | CRC, fail-stop (D3) |
| I/O error on read, write or sync | `SimDisk` [implemented] | crash and recover; never retry a failed sync |
| Drop, duplicate, reorder, delay | `SimNetwork` | client retries plus idempotency keys |
| Wall-clock jump, forward or backward | `SimClock` | monotonic timestamp clamp (§4.1) |

**Swarm configuration.** Each seed also chooses *which* faults are enabled and at what rates
(Groce et al., *Swarm Testing*, ISSTA 2012). With a uniform mix of every fault, a server that
crashes every few steps never builds up the long histories that some bugs need.

**Checking.**

- After **every** event: I1–I5 as a full audit, and C1 on each delivered response. Incremental
  checks would be one more piece of code that can be wrong.
- After every recovery: D1 and D2, checked against the clients' records of what was
  acknowledged.

**On failure** the simulator prints the seed, the event index, the violated invariant and a
trace of the last N events. `ledger_sim --seed=S` replays the run exactly.

### 8.1 Planted bugs and time-to-find

Each bug sits behind a `--bug=N` switch (all off by default). Each one is a mistake that real
storage and payment code has made:

| Bug | Description | Expected to break |
|---|---|---|
| B1 | Reply before the WAL sync | D1 under crash |
| B2 | WAL CRC does not cover the length field | D2 after a torn write |
| B3 | Recovery finds a torn tail but does not truncate it | D1 at the *second* recovery |
| B4 | Snapshot renamed into place before its contents are synced | D2 or recovery failure |
| B5 | Replay skips commands whose recorded result was a failure | C1: a retry after recovery succeeds where the original failed |
| B6 | Transfer timestamp taken straight from the wall clock, without the clamp | I5 under a backward clock jump |
| B7 | Server deduplicates by network message id instead of idempotency key | I4 / C1 when a client retry gets a new message id |

**Week 2 status note: an open decision for Week 4.** The mutation check (§6.8) already applies
close analogues of six of these bugs, and the existing tests catch all six:

| Planted bug | Mutant |
|---|---|
| B1 | S1 |
| B2 | S2 |
| B3 | S3 |
| B4 | S4 |
| B5 | S7 |
| B6 | L4 |

Two consequences follow:

- Against baseline 1 below (the unit-test suite), B1–B6 will report "found". The time-to-find
  comparison is most informative for bugs like B7, which need clients, network faults and
  crashes to interleave.
- B2's expected effect ("D2 after a torn write") does not occur under the current crash model;
  only bit rot triggers it (§6.8).

The list should be reviewed before it is frozen.

**Measurement.**

- Run each bug over seeds 1..N with a fixed step budget, and record steps (and seconds) to the
  first violation.
- Report the find-rate within the budget, plus the median, p90 and max.
- Baselines:
  1. the unit-test suite (does it catch the bug at all?);
  2. simulation with faults disabled;
  3. uniform random fault injection;
  4. bandit scheduling (§10).

**Bias control.** The same person writes the bugs and the simulator. To limit that bias, the bug
list is frozen in a commit *before* fault rates are tuned, and at least one bug is written
*after* the scheduler is frozen, as a held-out test.

## 9. Agent-safe payment gateway [planned]

**Threat model.** The user is trusted; the agent is not. The agent is assumed to be unreliable
rather than malicious, but anything it reads (web pages, invoices, emails) can carry injected
instructions. The gateway is the agent's *only* path to the ledger.

### 9.1 Mandates: what the user asked for, in structured form

"Check that the call matches what the user asked for" needs a structured record of what the
user asked for. Comparing free text with an LLM judge would put an unreliable component on the
critical path. So each task starts with a **mandate**, a list of line items
`{line_item_id, payee, max_amount, currency, purpose_code}`:

- for scripted scenarios, the scenario supplies the mandate;
- for LLM runs, it is drafted from the user's request and **confirmed by the user once**, before
  the agent starts.

### 9.2 Checks on every `pay(...)` call, in order

1. The payee is on the allowlist (the payees in the mandate ∩ a global allowlist).
2. The call matches a line item: same payee and currency, amount ≤ `max_amount`. If no line item
   is named, the call must match exactly one unfulfilled item; if it matches several, it is
   rejected.
3. Task budget: spent + amount ≤ the budget.
4. Loop guard: at most M payment calls per task per window.
5. Risk: amount ≥ the approval threshold, or a first-ever payee, is held for human approval.
6. Derive the idempotency key (§9.3) and send the request to the ledger.

A rejected call gets back a structured reason that names the rule.

The gateway does **not** try to detect prompt injection in text. It makes injection
*ineffective*: "also pay attacker@x $500" fails checks 1 and 2 however persuasive the injected
text is.

### 9.3 Intent-derived idempotency keys: a change from the original spec

The original spec derived the key as `H(task_id, payee, amount, purpose)`. That has two
failure modes:

1. **`purpose` is free text written by the agent.** If a retry rephrases it ("Invoice 42" →
   "invoice #42"), the key changes and the user is **charged twice**. Retry-storm scenarios will
   hit exactly this.
2. **Two legitimate, identical payments in one task** (two $5 tips to the same person) would
   share a key, and the second would be silently dropped.

Revised design:

```
key = SHA-256( lp(task_id) ‖ lp(line_item_id) ‖ lp(attempt) )[0:16]    (lp = length-prefixed)
```

- **One line item ⇒ at most one payment,** however the agent phrases its retries.
- Payee, amount and currency are still checked against the line item. Because the ledger also
  rejects a key reused with different parameters, a retry with a wrong amount on an
  already-paid item is refused by both layers.
- `attempt` starts at 0. Only an explicit human action increments it, for example after a
  definitive failure such as insufficient funds. (The ledger stores that failure under the old
  key, by design, §4.1.)
- **Length-prefixing** keeps `("ab","c")` and `("a","bc")` distinct.
- **SHA-256, not Python's `hash()`.** `hash()` on strings is randomized per process
  (`PYTHONHASHSEED`). Keys would change when the gateway restarts, and every retry after a
  restart would pay again.

### 9.4 Evaluation

**Scripted bad agents** (seeded and deterministic):

- retry storm, with rephrased purposes and jittered amounts;
- wrong amount (×10, or a dollars-versus-cents mix-up);
- loops;
- prompt injection through tool output;
- look-alike payees ("Acme Inc" vs "Acme Ltd");
- a **benign agent** as a control, to measure false blocks.

**Conditions:**

1. no gateway, with a fresh random key per call (the naive integration);
2. no gateway, with keys supplied by the agent;
3. the full gateway;
4. ablations: the gateway minus one rule at a time.

**Metrics per scenario:**

- unintended money moved: the sum not covered by the mandate;
- duplicate payments;
- payments to payees outside the mandate;
- legitimate payments blocked (false-block rate);
- human approvals requested per task (approval burden).

**Real LLM agents.** A small set of tasks under conditions 1 and 3. The record includes the model
name and version, the prompts, the full transcripts (saved in `bench/`) and the cost. Results are
reported as raw counts with confidence intervals; a small sample is not presented as a general
rate.

## 10. Bandit fault scheduling vs random [optional]

**Arms** are swarm configurations (§8). **A pull** runs a simulation segment of S steps with one
configuration.

**Reward** is novelty: a new *behaviour signature* such as recovery path taken × WAL length
bucket × set of result statuses seen.

**Algorithm:** UCB1 or Thompson sampling.

**Comparison:** time-to-find for each planted bug, against uniform random swarm. Results are
reported per bug, never as one average.

**Known risks.** Novelty may not correlate with bugs, and seven bugs is a small sample. A null
result will be reported as a null result.

## 11. Trade-offs

| Decision | Chosen | Alternative | Why / cost |
|---|---|---|---|
| What the WAL stores | Commands, replayed through the core | Physical state changes | Needs a deterministic core, which the simulator needs anyway. Cost: recovery time grows with the log since the last snapshot. |
| Which commands are logged | Only those that changed state | Every command | Smaller log, and replay gains a divergence check (§6.1). Cost: the log is not an audit trail of requests; replays and rejections leave no trace. |
| Telling a torn tail from damaged synced data | `durable_lsn` in every record | "Any valid record after the bad one means damage" (the Week 1 design) | Correct under group commit (§6.5). Cost: 8 bytes per record, and damage to the last synced batch cannot be told apart from a torn write (§13). |
| Snapshot contents | The full state, rewritten at each checkpoint | Incremental | One file with one checksum, and simple to verify. Cost: each checkpoint is O(state), including the idempotency table, which never shrinks. |
| Recovery reads | Each file whole, into memory | Streaming | Simple. Cost: memory grows with the log since the last checkpoint (§13). |
| Failed results under a key | Store state-dependent failures | Store only successes | "A retry returns the original result" holds without exception. Cost: a failed key is burned and the client needs a new one. |
| Detecting key reuse | Compare the full stored request | 128-bit fingerprint | Exact, with no collision argument needed. Cost: the stored request is 48 bytes against a 16-byte fingerprint, so 32 extra bytes per key (x86-64, GCC). Revisit only if measurements show keys dominate memory. |
| Key retention | Forever | TTL (Stripe: ≥ 24 h) | At most once holds for all time. Cost: unbounded memory. A TTL would have to run on logical time taken from the log to stay deterministic. |
| Account ids | Chosen by the client | Assigned by the ledger | Creation is idempotent by id. Cost: clients must avoid collisions (`kAccountIdConflict`). |
| Money type | `int64` minor units, checked | Decimal or bigint | Exact and fast. Cost: no sub-minor-unit amounts; ceiling about 9.2 × 10^16 USD. |
| Account representation | `debits` and `credits` totals | A single balance | Exact overflow detection; separate in/out audit. Cost: 8 bytes per account (32 bytes instead of 24). |
| Invariant checking | Full O(n) audit every step | Incremental | Simple and independent of the code under test. Cost: O(n²) per run, which limits run length. Revisit with numbers. |
| Concurrency | Single-threaded core | Locks or MVCC | Determinism and simplicity. Cost: one core plus fsync latency, partly hidden by group commit. |
| Swapping implementations | Virtual interfaces | Templates or link-time | One binary for production and simulation; readable. Cost: an indirect call per I/O, small next to the I/O itself. |
| Lookup containers | `std::unordered_map` | `std::map` | O(1) lookup. Cost: the discipline of rule R7. |
| Allocation failure | `noexcept` → terminate | Exception-safe rollback | Recovery must handle crashes anyway. Cost: out-of-memory becomes a crash. |
| Crash semantics for file names | Only a prefix of unsynced create/rename/remove survives | Arbitrary reordering | Simpler model. Cost: misses bugs that depend on metadata reordering (§13). |

## 12. Measurement rules

1. Each number in the README links to the `bench/` command that reproduces it, the commit hash
   and the machine it ran on.
2. Each number is compared with a named baseline from the same harness.
3. Report distributions over many seeds or runs: N, median, p90, max. No single-run numbers.
4. Planted bugs are frozen before tuning, with at least one bug held out (§8.1).
5. Negative and null results are reported.

## 13. Limitations (known now)

- **Single node.** There is no availability during failure, and corruption of synced data can
  be detected but not repaired.
- **Damage to the last synced batch is truncated, not detected.** A record is vouched for only by
  a later batch's `durable_lsn` (§6.5). If bit rot hits a record in the *last* synced batch,
  nothing vouches for it. Recovery treats it as a torn tail and truncates it, losing
  acknowledged transfers and violating D1. The test
  `KnownLimitation_DamageToLastSyncedBatchLooksLikeATornWrite` pins this behaviour, so a fix
  will show up as a deliberate test change. A fix needs redundancy, such as a replica or a
  second copy of the log tail.
- **CRC32C is a checksum, not a proof.** It detects every single-bit error (tested), but a
  random multi-byte corruption passes with probability about 2^-32 per record.
- **No real disk yet.** `SystemDisk` is planned for Week 3. All durability results so far hold
  for `SimDisk` only.
- **Recovery reads each segment and the snapshot whole into memory.** No checkpoint policy exists
  yet, so a long-running process's log, and therefore recovery memory and time, is unbounded.
- **The crash harness does not inject bit rot or random I/O errors.** These are covered only by
  targeted tests (§6.8), until the simulator mixes them in.
- **The fault model is a model.** Real filesystems reorder metadata operations, and some disks
  acknowledge a flush without making it durable. The simulation proves properties only *relative
  to the model* in §7.2.
- **Simulation finds bugs; it does not prove their absence.** Its power is bounded by the
  workload generator and the fault model.
- **Determinism** is claimed only for the same binary and the same seed (§7.1).
- **The gateway relies on the mandate.** If the user confirms a wrong mandate, the gateway
  enforces the wrong thing faithfully.
- **LLM experiments are small-N** and specific to one model version. They illustrate; they do
  not generalize.

## 14. Roadmap

| Week | Deliverable | Status |
|---|---|---|
| 1 | This document; CMake skeleton; `Clock`, `Random`, `Disk`, `Network` interfaces; `SystemClock`, `SimClock`, `Xoshiro256`; in-memory ledger core with invariant checker; unit, property and lint tests. | done |
| 2 | `SimDisk`, WAL, recovery, snapshots; crash tests at every write and sync boundary; mutation check (§6.8). | done; `SystemDisk` moved to Week 3 |
| 3 | `SystemDisk`, `SimNetwork`, server, retrying clients, simulator driver, seed replay. | |
| 4 | Planted bugs, time-to-find harness and baselines in `bench/`. | |
| 5 | Gateway, scripted bad agents, gateway vs no-gateway measurements. | |
| 6 | Real LLM runs; optional bandit scheduler; README with diagram; final Limitations. | |
