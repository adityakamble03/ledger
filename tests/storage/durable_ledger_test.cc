// Targeted recovery scenarios, each built deterministically. The exhaustive
// crash-point exploration is in crash_test.cc.
#include "storage/durable_ledger.h"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

#include "core/invariants.h"
#include "env/random.h"
#include "sim/sim_disk.h"
#include "storage/snapshot.h"

namespace ledger::storage {
namespace {

using currency::kUSD;
using sim::SimDisk;

IdempotencyKey key(std::uint64_t n) { return {.hi = 0xD15C, .lo = n}; }

TransferRequest pay(std::uint64_t k, AccountId from, AccountId to, Amount amount) {
  return {.key = key(k), .debit_account = from, .credit_account = to, .amount = amount, .currency = kUSD};
}

std::unique_ptr<DurableLedger> open_ok(SimDisk& disk) {
  DurableLedger::OpenResult r = DurableLedger::open(disk);
  EXPECT_EQ(r.status, StoreStatus::kOk) << to_string(r.status) << ": " << r.detail;
  return std::move(r.ledger);
}

// Accounts 1 (bank, may go negative), 2 and 3; then two transfers. Five records.
void populate(DurableLedger& db) {
  ASSERT_EQ(db.create_account({.id = 1, .currency = kUSD, .allow_negative = true}), Status::kOk);
  ASSERT_EQ(db.create_account({.id = 2, .currency = kUSD}), Status::kOk);
  ASSERT_EQ(db.create_account({.id = 3, .currency = kUSD}), Status::kOk);
  ASSERT_EQ(db.transfer(pay(1, 1, 2, 100), 1'000).status, Status::kOk);
  ASSERT_EQ(db.transfer(pay(2, 2, 3, 40), 2'000).status, Status::kOk);
}

std::set<std::string> names(const SimDisk& disk) {
  const std::vector<std::string> list = disk.names();
  return {list.begin(), list.end()};
}

// Byte offsets of the intact records in a segment file.
std::vector<std::size_t> record_offsets(const SimDisk& disk, Lsn first_lsn) {
  const std::vector<std::byte> data = disk.contents(segment_name(first_lsn)).value();
  std::vector<std::size_t> offsets;
  for (std::size_t off = 0; off < data.size();) {
    const std::optional<ParsedRecord> r = parse_record(data, off);
    if (!r) break;
    offsets.push_back(off);
    off += r->size;
  }
  return offsets;
}

void write_file(SimDisk& disk, std::string_view name, const std::vector<std::byte>& bytes) {
  IoResult<std::unique_ptr<File>> f = disk.open(name, OpenMode::kOpenOrCreate);
  ASSERT_TRUE(f.ok());
  ASSERT_EQ(f.value->write(f.value->size(), bytes), IoStatus::kOk);
  ASSERT_EQ(f.value->sync(), IoStatus::kOk);
  ASSERT_EQ(disk.sync_namespace(), IoStatus::kOk);
}

class DurableLedgerTest : public ::testing::Test {
 protected:
  Xoshiro256 rng_{1};
  SimDisk disk_{rng_};
};

TEST_F(DurableLedgerTest, FreshDiskStartsEmptyWithOneSegment) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  ASSERT_NE(db, nullptr);
  EXPECT_TRUE(db->ledger().state() == LedgerState{});
  EXPECT_EQ(db->last_lsn(), 0u);
  EXPECT_EQ(db->durable_lsn(), 0u);
  EXPECT_EQ(names(disk_), std::set<std::string>{segment_name(1)});
  EXPECT_FALSE(disk_.has_unsynced_data());
}

TEST_F(DurableLedgerTest, OnlyStateChangingCommandsAreLogged) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  ASSERT_EQ(db->create_account({.id = 1, .currency = kUSD, .allow_negative = true}), Status::kOk);
  EXPECT_EQ(db->last_lsn(), 1u);
  ASSERT_EQ(db->create_account({.id = 2, .currency = kUSD}), Status::kOk);
  EXPECT_EQ(db->last_lsn(), 2u);
  EXPECT_EQ(db->create_account({.id = 2, .currency = kUSD}), Status::kAccountExists);
  EXPECT_EQ(db->create_account({.id = 0, .currency = kUSD}), Status::kInvalidAccountId);
  EXPECT_EQ(db->last_lsn(), 2u);

  EXPECT_EQ(db->transfer(pay(1, 1, 2, 10), 0).status, Status::kOk);
  EXPECT_EQ(db->last_lsn(), 3u);
  EXPECT_TRUE(db->transfer(pay(1, 1, 2, 10), 0).replayed);  // replay: nothing new
  EXPECT_EQ(db->transfer(pay(1, 1, 2, 11), 0).status, Status::kIdempotencyKeyReused);
  EXPECT_EQ(db->transfer(pay(2, 1, 2, 0), 0).status, Status::kInvalidAmount);
  EXPECT_EQ(db->last_lsn(), 3u);

  EXPECT_EQ(db->transfer(pay(3, 2, 1, 999), 0).status, Status::kInsufficientFunds);  // recorded
  EXPECT_EQ(db->last_lsn(), 4u);
}

TEST_F(DurableLedgerTest, CommitIsTheDurabilityPoint) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  populate(*db);
  EXPECT_EQ(db->last_lsn(), 5u);
  EXPECT_EQ(db->durable_lsn(), 0u);
  ASSERT_EQ(db->commit(), StoreStatus::kOk);
  EXPECT_EQ(db->durable_lsn(), 5u);
  const LedgerState committed = db->ledger().state();

  // Work after the last commit never reached the disk: a crash loses it.
  ASSERT_EQ(db->transfer(pay(9, 1, 3, 5), 3'000).status, Status::kOk);
  db.reset();
  disk_.power_loss();

  DurableLedger::OpenResult r = DurableLedger::open(disk_);
  ASSERT_EQ(r.status, StoreStatus::kOk) << r.detail;
  EXPECT_TRUE(r.ledger->ledger().state() == committed);
  EXPECT_EQ(r.info.replayed_from, 1u);
  EXPECT_EQ(r.info.replayed_to, 5u);
  EXPECT_EQ(r.ledger->last_lsn(), 5u);
}

TEST_F(DurableLedgerTest, CheckpointWritesSnapshotAndDropsOldSegments) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  populate(*db);
  ASSERT_EQ(db->checkpoint(), StoreStatus::kOk);
  EXPECT_EQ(names(disk_), (std::set<std::string>{"snapshot", segment_name(6)}));

  ASSERT_EQ(db->transfer(pay(3, 3, 2, 15), 4'000).status, Status::kOk);
  ASSERT_EQ(db->commit(), StoreStatus::kOk);
  const LedgerState expected = db->ledger().state();
  db.reset();
  disk_.power_loss();

  DurableLedger::OpenResult r = DurableLedger::open(disk_);
  ASSERT_EQ(r.status, StoreStatus::kOk) << r.detail;
  EXPECT_EQ(r.info.snapshot_lsn, 5u);
  EXPECT_EQ(r.info.replayed_from, 6u);
  EXPECT_EQ(r.info.replayed_to, 6u);
  EXPECT_TRUE(r.ledger->ledger().state() == expected);
}

TEST_F(DurableLedgerTest, RepeatedCheckpointWithoutNewWorkChangesNothing) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  populate(*db);
  ASSERT_EQ(db->checkpoint(), StoreStatus::kOk);
  const std::uint64_t ops = disk_.mutating_ops();
  ASSERT_EQ(db->checkpoint(), StoreStatus::kOk);
  EXPECT_EQ(disk_.mutating_ops(), ops);
}

TEST_F(DurableLedgerTest, TornTailIsTruncatedAndLoggingContinues) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  populate(*db);
  ASSERT_EQ(db->commit(), StoreStatus::kOk);
  const LedgerState committed = db->ledger().state();
  db.reset();

  // Half of a record for lsn 6: what a crash mid-append leaves behind.
  std::vector<std::byte> record;
  append_record(record, WalRecord{.lsn = 6, .durable_lsn = 5,
                                  .command = TransferCommand{.request = pay(7, 1, 2, 1), .now = 9}});
  record.resize(record.size() / 2);
  write_file(disk_, segment_name(1), record);

  DurableLedger::OpenResult r = DurableLedger::open(disk_);
  ASSERT_EQ(r.status, StoreStatus::kOk) << r.detail;
  EXPECT_EQ(r.info.truncated_bytes, record.size());
  EXPECT_TRUE(r.ledger->ledger().state() == committed);

  // New records go where the torn one was, and survive the next recovery.
  ASSERT_EQ(r.ledger->transfer(pay(8, 1, 3, 2), 5'000).status, Status::kOk);
  ASSERT_EQ(r.ledger->commit(), StoreStatus::kOk);
  const LedgerState expected = r.ledger->ledger().state();
  r.ledger.reset();
  disk_.power_loss();
  DurableLedger::OpenResult again = DurableLedger::open(disk_);
  ASSERT_EQ(again.status, StoreStatus::kOk) << again.detail;
  EXPECT_EQ(again.info.truncated_bytes, 0u);
  EXPECT_TRUE(again.ledger->ledger().state() == expected);
}

// Two committed batches: lsns 1-3, then 4-5 (whose records say "1-3 are
// durable"). Damage to lsn 2 is provably damage to synced data.
TEST_F(DurableLedgerTest, DamagedSyncedRecordIsDetectedNotTruncated) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  ASSERT_EQ(db->create_account({.id = 1, .currency = kUSD, .allow_negative = true}), Status::kOk);
  ASSERT_EQ(db->create_account({.id = 2, .currency = kUSD}), Status::kOk);
  ASSERT_EQ(db->create_account({.id = 3, .currency = kUSD}), Status::kOk);
  ASSERT_EQ(db->commit(), StoreStatus::kOk);
  ASSERT_EQ(db->transfer(pay(1, 1, 2, 100), 1'000).status, Status::kOk);
  ASSERT_EQ(db->transfer(pay(2, 2, 3, 40), 2'000).status, Status::kOk);
  ASSERT_EQ(db->commit(), StoreStatus::kOk);
  db.reset();

  const std::vector<std::size_t> offsets = record_offsets(disk_, 1);
  ASSERT_EQ(offsets.size(), 5u);
  disk_.flip_bit(segment_name(1), offsets[1] + kWalHeaderSize, 0);  // inside lsn 2's payload

  const DurableLedger::OpenResult r = DurableLedger::open(disk_);
  EXPECT_EQ(r.status, StoreStatus::kCorrupt);
  EXPECT_NE(r.detail.find("were durable"), std::string::npos) << r.detail;
}

// KNOWN LIMITATION (DESIGN.md §13). The last synced batch has no later record
// to vouch for it, so bit rot there looks exactly like a torn write. Recovery
// truncates it and an acknowledged transfer is lost. This test pins the
// current behaviour so that any change to it is deliberate.
TEST_F(DurableLedgerTest, KnownLimitation_DamageToLastSyncedBatchLooksLikeATornWrite) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  populate(*db);
  ASSERT_EQ(db->commit(), StoreStatus::kOk);  // lsns 1-5 acknowledged
  db.reset();

  const std::vector<std::size_t> offsets = record_offsets(disk_, 1);
  ASSERT_EQ(offsets.size(), 5u);
  disk_.flip_bit(segment_name(1), offsets[4] + kWalHeaderSize, 0);  // lsn 5

  const DurableLedger::OpenResult r = DurableLedger::open(disk_);
  ASSERT_EQ(r.status, StoreStatus::kOk) << r.detail;
  EXPECT_GT(r.info.truncated_bytes, 0u);
  EXPECT_EQ(r.ledger->last_lsn(), 4u);                       // lsn 5 is gone...
  EXPECT_FALSE(r.ledger->ledger().find_transfer(2).has_value());  // ...and with it a transfer
}

TEST_F(DurableLedgerTest, CorruptSnapshotIsDetected) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  populate(*db);
  ASSERT_EQ(db->checkpoint(), StoreStatus::kOk);
  db.reset();
  disk_.flip_bit("snapshot", 30, 2);
  const DurableLedger::OpenResult r = DurableLedger::open(disk_);
  EXPECT_EQ(r.status, StoreStatus::kCorrupt);
}

// A snapshot with a valid checksum can still hold an inconsistent state (from a
// bug, say). Recovery audits it before trusting it.
TEST_F(DurableLedgerTest, SnapshotThatBreaksInvariantsIsRejected) {
  LedgerState bad;
  bad.accounts[1] = Account{.id = 1, .currency = kUSD, .credits = 50};  // money from nowhere
  write_file(disk_, "snapshot", encode_snapshot(bad, 0));
  const DurableLedger::OpenResult r = DurableLedger::open(disk_);
  EXPECT_EQ(r.status, StoreStatus::kCorrupt);
  EXPECT_NE(r.detail.find("invariants"), std::string::npos) << r.detail;
}

TEST_F(DurableLedgerTest, MissingRecordsBetweenSegmentsAreDetected) {
  std::vector<std::byte> first, second;
  append_record(first, WalRecord{.lsn = 1, .durable_lsn = 0,
                                 .command = CreateAccountCommand{.spec = {.id = 1, .currency = kUSD}}});
  append_record(first, WalRecord{.lsn = 2, .durable_lsn = 1,
                                 .command = CreateAccountCommand{.spec = {.id = 2, .currency = kUSD}}});
  append_record(second, WalRecord{.lsn = 5, .durable_lsn = 4,
                                  .command = CreateAccountCommand{.spec = {.id = 5, .currency = kUSD}}});
  write_file(disk_, segment_name(1), first);
  write_file(disk_, segment_name(5), second);  // lsns 3 and 4 are missing
  EXPECT_EQ(DurableLedger::open(disk_).status, StoreStatus::kCorrupt);
}

TEST_F(DurableLedgerTest, ReplayThatDoesNotReproduceItsEffectIsDetected) {
  std::vector<std::byte> log;
  const AccountSpec spec{.id = 1, .currency = kUSD};
  append_record(log, WalRecord{.lsn = 1, .durable_lsn = 0, .command = CreateAccountCommand{.spec = spec}});
  append_record(log, WalRecord{.lsn = 2, .durable_lsn = 1, .command = CreateAccountCommand{.spec = spec}});
  write_file(disk_, segment_name(1), log);
  const DurableLedger::OpenResult r = DurableLedger::open(disk_);
  EXPECT_EQ(r.status, StoreStatus::kCorrupt);
  EXPECT_NE(r.detail.find("did not reproduce"), std::string::npos) << r.detail;
}

// After a process crash, records that were written but never synced are still
// in the OS page cache, so recovery reads them back. Clients that retry are
// then told "already done". Unless recovery syncs what it read, a later power
// loss can erase those acknowledged transfers.
TEST(DurableLedgerCrashTest, RecoverySyncsWhatItReadBackAfterAProcessCrash) {
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    SCOPED_TRACE(testing::Message() << "seed=" << seed);
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    std::unique_ptr<DurableLedger> db = open_ok(disk);
    populate(*db);
    disk.die_after(1);  // the commit's write lands; its sync does not
    ASSERT_EQ(db->commit(), StoreStatus::kIoError);
    EXPECT_TRUE(db->failed());
    db.reset();
    disk.process_crash();

    std::unique_ptr<DurableLedger> recovered = open_ok(disk);
    ASSERT_NE(recovered, nullptr);
    ASSERT_EQ(recovered->last_lsn(), 5u);  // read back from the page cache
    // A client retries transfer 2 and is told it already happened.
    const TransferResult retry = recovered->transfer(pay(2, 2, 3, 40), 2'000);
    EXPECT_TRUE(retry.replayed);
    ASSERT_EQ(recovered->commit(), StoreStatus::kOk);  // nothing new to write
    recovered.reset();

    disk.power_loss();
    std::unique_ptr<DurableLedger> after = open_ok(disk);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->last_lsn(), 5u);
    EXPECT_TRUE(after->ledger().find_transfer(2).has_value());
  }
}

TEST_F(DurableLedgerTest, FailedCommitIsFatalAndNeverRetried) {
  std::unique_ptr<DurableLedger> db = open_ok(disk_);
  populate(*db);
  disk_.die_after(0);
  EXPECT_EQ(db->commit(), StoreStatus::kIoError);
  EXPECT_TRUE(db->failed());
  const std::uint64_t ops = disk_.mutating_ops();
  disk_.process_crash();  // the disk works again...
  EXPECT_EQ(db->commit(), StoreStatus::kIoError);  // ...but this object stays failed
  EXPECT_EQ(db->checkpoint(), StoreStatus::kIoError);
  EXPECT_EQ(disk_.mutating_ops(), ops);  // and did not touch the disk
}

TEST_F(DurableLedgerTest, IoErrorDuringOpenIsReported) {
  disk_.die_after(0);
  const DurableLedger::OpenResult r = DurableLedger::open(disk_);
  EXPECT_EQ(r.status, StoreStatus::kIoError);
  EXPECT_EQ(r.ledger, nullptr);
}

}  // namespace
}  // namespace ledger::storage
