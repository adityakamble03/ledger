// Crash-point exploration: crash at EVERY write and sync boundary
// (DESIGN.md §6, invariants D1 and D2).
//
// For each workload seed, run a fixed workload once to count its mutating disk
// operations T. Then, for every k in [0, T] and several crash seeds:
//   1. Run the workload on a fresh SimDisk that dies after k operations. The
//      ledger stops at its first I/O error, as the server will.
//   2. Crash: either power loss (unsynced data lost, kept or torn) or a process
//      crash (the OS page cache survives).
//   3. Recover. Sometimes crash again during recovery itself, then recover again.
//   4. Check I1-I5, and that the recovered state equals the reference state
//      after some prefix p of the commands with acked <= p <= issued.
//      p >= acked is D1 (nothing acknowledged is lost); "a prefix" is D2.
//   5. Clients retry every unacknowledged command; commit; power loss;
//      recover. The state must equal the reference after all issued commands.
//   6. Finish the workload; commit; power loss; recover. The state must equal
//      the final reference.
//
// Replay one workload seed:  LEDGER_SEED=<seed> ledger_tests --gtest_filter='CrashTest.*'
#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "core/invariants.h"
#include "env/random.h"
#include "sim/sim_disk.h"
#include "storage/durable_ledger.h"

namespace ledger::storage {
namespace {

using sim::SimDisk;

struct Op {
  enum class Kind { kCreateAccount, kTransfer, kCommit, kCheckpoint };
  Kind kind = Kind::kCommit;
  AccountSpec spec{};
  TransferRequest request{};
  Timestamp now = 0;

  bool is_command() const { return kind == Kind::kCreateAccount || kind == Kind::kTransfer; }
};

std::vector<Op> make_workload(std::uint64_t seed) {
  Xoshiro256 rng(seed);
  std::vector<Op> ops;
  auto create = [&ops](AccountSpec spec) {
    ops.push_back({.kind = Op::Kind::kCreateAccount, .spec = spec});
  };
  create({.id = 1, .currency = currency::kUSD, .allow_negative = true});
  for (AccountId id = 2; id <= 5; ++id) create({.id = id, .currency = currency::kUSD});
  ops.push_back({.kind = Op::Kind::kCommit});

  std::vector<TransferRequest> sent;
  Timestamp now = 1'000'000;
  for (std::uint64_t i = 1; i <= 40; ++i) {
    now += rng.range(-300, 1'000);  // the wall clock sometimes steps back
    if (rng.chance(1, 10)) {
      create({.id = static_cast<AccountId>(rng.range(2, 8)), .currency = currency::kUSD});
    } else if (!sent.empty() && rng.chance(1, 5)) {
      // A client retry of an earlier request.
      ops.push_back({.kind = Op::Kind::kTransfer,
                     .request = sent[static_cast<std::size_t>(rng.uniform(sent.size()))],
                     .now = now});
    } else {
      const TransferRequest req{.key = {.hi = seed, .lo = i},
                                .debit_account = rng.chance(1, 2) ? AccountId{1}
                                                                  : static_cast<AccountId>(rng.range(2, 8)),
                                .credit_account = static_cast<AccountId>(rng.range(2, 8)),
                                .amount = rng.range(1, 200),
                                .currency = currency::kUSD};
      sent.push_back(req);
      ops.push_back({.kind = Op::Kind::kTransfer, .request = req, .now = now});
    }
    if (rng.chance(1, 3)) ops.push_back({.kind = Op::Kind::kCommit});
    if (rng.chance(1, 10)) ops.push_back({.kind = Op::Kind::kCheckpoint});
  }
  ops.push_back({.kind = Op::Kind::kCommit});
  return ops;
}

// refs[i] = the state after the first i commands, executed by a plain in-memory Ledger.
std::vector<LedgerState> reference_states(const std::vector<Op>& ops) {
  Ledger ledger;
  std::vector<LedgerState> refs{ledger.state()};
  for (const Op& op : ops) {
    if (op.kind == Op::Kind::kCreateAccount) {
      (void)ledger.create_account(op.spec);
    } else if (op.kind == Op::Kind::kTransfer) {
      (void)ledger.transfer(op.request, op.now);
    } else {
      continue;
    }
    refs.push_back(ledger.state());
  }
  return refs;
}

void apply_command(DurableLedger& db, const Op& op) {
  if (op.kind == Op::Kind::kCreateAccount) {
    (void)db.create_account(op.spec);
  } else {
    (void)db.transfer(op.request, op.now);
  }
}

// Tracks what the clients have been told.
struct Progress {
  std::size_t issued = 0;          // commands applied in memory
  std::size_t acked = 0;           // commands whose responses have been released
  std::vector<Lsn> wait_lsn;       // per issued command: release once durable_lsn >= this
  std::size_t stopped_at_op = 0;   // index of the op that failed, or ops.size()
};

// Runs ops[first_op...] until the end or the first I/O error.
void run(DurableLedger& db, const std::vector<Op>& ops, std::size_t first_op, Progress& p) {
  for (std::size_t i = first_op; i < ops.size(); ++i) {
    const Op& op = ops[i];
    if (op.is_command()) {
      apply_command(db, op);
      p.wait_lsn.push_back(db.last_lsn());
      ++p.issued;
      continue;
    }
    const StoreStatus s = op.kind == Op::Kind::kCommit ? db.commit() : db.checkpoint();
    if (s != StoreStatus::kOk) {
      p.stopped_at_op = i;
      return;
    }
    while (p.acked < p.issued && p.wait_lsn[p.acked] <= db.durable_lsn()) ++p.acked;
  }
  p.stopped_at_op = ops.size();
}

// Evidence that the exploration reached the interesting cases.
struct Coverage {
  int cases = 0;
  int torn_tails_truncated = 0;
  int unacked_work_recovered = 0;  // p > acked
  int unacked_work_lost = 0;       // p < issued
  int recovered_from_snapshot = 0;
  int crashed_during_recovery = 0;
};

enum class CrashKind { kPowerLoss, kProcessCrash };

// Opens the ledger. If `crash_during_recovery`, first lets the disk die a few
// operations into recovery (power loss, retry) to check that recovery is
// itself crash-safe.
std::unique_ptr<DurableLedger> recover(SimDisk& disk, Random& rng, bool crash_during_recovery,
                                       Coverage& cov, RecoveryInfo* info = nullptr) {
  for (int attempt = 0;; ++attempt) {
    const bool sabotage = crash_during_recovery && attempt < 2;
    if (sabotage) disk.die_after(rng.uniform(4));
    DurableLedger::OpenResult r = DurableLedger::open(disk);
    disk.stay_alive();
    if (r.status == StoreStatus::kOk) {
      if (info != nullptr) *info = r.info;
      return std::move(r.ledger);
    }
    EXPECT_TRUE(sabotage && r.status == StoreStatus::kIoError)
        << "recovery failed: " << to_string(r.status) << ": " << r.detail;
    if (!sabotage) return nullptr;
    ++cov.crashed_during_recovery;
    disk.power_loss();
  }
}

std::size_t matching_prefix(const std::vector<LedgerState>& refs, const LedgerState& state,
                            std::size_t lo, std::size_t hi) {
  for (std::size_t p = lo; p <= hi; ++p) {
    if (refs[p] == state) return p;
  }
  return SIZE_MAX;
}

void run_case(const std::vector<Op>& ops, const std::vector<LedgerState>& refs,
              std::uint64_t crash_after, std::uint64_t crash_seed, CrashKind kind, Coverage& cov) {
  ++cov.cases;
  Xoshiro256 rng(crash_seed);
  SimDisk disk(rng);
  std::vector<std::size_t> command_ops;
  for (std::size_t i = 0; i < ops.size(); ++i) {
    if (ops[i].is_command()) command_ops.push_back(i);
  }
  const std::size_t n = command_ops.size();

  // 1. Run until the disk dies.
  Progress p;
  disk.die_after(crash_after);
  {
    DurableLedger::OpenResult opened = DurableLedger::open(disk);
    if (opened.status == StoreStatus::kOk) {
      run(*opened.ledger, ops, 0, p);
    } else {
      ASSERT_EQ(opened.status, StoreStatus::kIoError) << opened.detail;
      p.stopped_at_op = 0;
    }
  }  // the ledger object is gone: the process is dead

  // 2-3. Crash and recover.
  if (kind == CrashKind::kPowerLoss) {
    disk.power_loss();
  } else {
    disk.process_crash();
  }
  RecoveryInfo info;
  std::unique_ptr<DurableLedger> db = recover(disk, rng, crash_seed % 2 == 1, cov, &info);
  ASSERT_NE(db, nullptr);
  cov.torn_tails_truncated += info.truncated_bytes > 0 ? 1 : 0;
  cov.recovered_from_snapshot += info.snapshot_lsn > 0 ? 1 : 0;

  // 4. Invariants, D1 and D2.
  {
    const LedgerState& got = db->ledger().state();
    const std::vector<Violation> violations = check_invariants(got);
    ASSERT_TRUE(violations.empty()) << format_violations(violations);
    const std::size_t prefix = matching_prefix(refs, got, p.acked, p.issued);
    ASSERT_NE(prefix, SIZE_MAX) << "recovered state is not the result of any prefix of commands in [acked="
                                << p.acked << ", issued=" << p.issued << "]";
    cov.unacked_work_recovered += prefix > p.acked ? 1 : 0;
    cov.unacked_work_lost += prefix < p.issued ? 1 : 0;
  }

  // 5. Clients retry everything they were not answered for, in order and with
  // the same inputs; then a clean power loss.
  for (std::size_t c = p.acked; c < p.issued; ++c) apply_command(*db, ops[command_ops[c]]);
  ASSERT_EQ(db->commit(), StoreStatus::kOk);
  ASSERT_TRUE(db->ledger().state() == refs[p.issued]);
  db.reset();
  disk.power_loss();
  db = recover(disk, rng, false, cov);
  ASSERT_NE(db, nullptr);
  ASSERT_TRUE(db->ledger().state() == refs[p.issued])
      << "acknowledged retries were lost by a power loss after recovery";

  // 6. Finish the workload (re-running the op that failed), then a power loss.
  Progress rest;
  run(*db, ops, p.stopped_at_op, rest);
  ASSERT_EQ(rest.stopped_at_op, ops.size());
  ASSERT_EQ(db->commit(), StoreStatus::kOk);
  ASSERT_TRUE(db->ledger().state() == refs[n]);
  db.reset();
  disk.power_loss();
  db = recover(disk, rng, false, cov);
  ASSERT_NE(db, nullptr);
  ASSERT_TRUE(db->ledger().state() == refs[n]) << "committed work lost at the final power loss";
  ASSERT_TRUE(check_invariants(db->ledger().state()).empty());
}

std::uint64_t count_ops(const std::vector<Op>& ops) {
  Xoshiro256 rng(0);
  SimDisk disk(rng);
  DurableLedger::OpenResult opened = DurableLedger::open(disk);
  EXPECT_EQ(opened.status, StoreStatus::kOk);
  Progress p;
  run(*opened.ledger, ops, 0, p);
  EXPECT_EQ(p.stopped_at_op, ops.size());
  EXPECT_EQ(p.acked, p.issued);
  return disk.mutating_ops();
}

TEST(CrashTest, EveryWriteAndSyncBoundary) {
  constexpr std::uint64_t kWorkloadSeeds = 12;
  constexpr std::uint64_t kCrashSeedsPerPoint = 2;

  std::vector<std::uint64_t> seeds;
  if (const char* env = std::getenv("LEDGER_SEED")) {
    seeds.push_back(std::strtoull(env, nullptr, 10));
  } else {
    for (std::uint64_t s = 1; s <= kWorkloadSeeds; ++s) seeds.push_back(s);
  }

  Coverage cov;
  std::uint64_t crash_points = 0;
  for (std::uint64_t seed : seeds) {
    const std::vector<Op> ops = make_workload(seed);
    const std::vector<LedgerState> refs = reference_states(ops);
    const std::uint64_t total_ops = count_ops(ops);
    crash_points += total_ops + 1;
    for (std::uint64_t k = 0; k <= total_ops; ++k) {
      for (std::uint64_t c = 0; c < kCrashSeedsPerPoint; ++c) {
        for (CrashKind kind : {CrashKind::kPowerLoss, CrashKind::kProcessCrash}) {
          const std::uint64_t crash_seed = seed * 1'000'003 + k * 101 + c * 2 + (kind == CrashKind::kProcessCrash);
          SCOPED_TRACE(testing::Message()
                       << "workload seed=" << seed << " crash after op " << k << "/" << total_ops
                       << " crash seed=" << crash_seed << " kind="
                       << (kind == CrashKind::kPowerLoss ? "power-loss" : "process-crash"));
          run_case(ops, refs, k, crash_seed, kind, cov);
          if (HasFailure()) return;
        }
      }
    }
  }

  std::printf(
      "[ crash   ] %llu crash points, %d cases: torn tails truncated %d, unacked work recovered %d, "
      "unacked work lost %d, recovered from snapshot %d, crashed during recovery %d\n",
      static_cast<unsigned long long>(crash_points), cov.cases, cov.torn_tails_truncated,
      cov.unacked_work_recovered, cov.unacked_work_lost, cov.recovered_from_snapshot,
      cov.crashed_during_recovery);

  // The exploration must actually reach the situations it claims to test.
  if (seeds.size() > 1) {
    EXPECT_GT(cov.torn_tails_truncated, 0);
    EXPECT_GT(cov.unacked_work_recovered, 0);
    EXPECT_GT(cov.unacked_work_lost, 0);
    EXPECT_GT(cov.recovered_from_snapshot, 0);
    EXPECT_GT(cov.crashed_during_recovery, 0);
  }
}

}  // namespace
}  // namespace ledger::storage
