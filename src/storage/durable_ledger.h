#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/ledger.h"
#include "env/disk.h"
#include "storage/wal.h"

namespace ledger::storage {

enum class StoreStatus : std::uint8_t {
  kOk,
  kIoError,  // the disk failed. Fatal: discard this object and recover (never retry)
  kCorrupt,  // stored data is damaged in a way recovery cannot safely repair: fail-stop
};

const char* to_string(StoreStatus s);

// What recovery found, for diagnostics and for tests that need coverage
// evidence (for example, "a torn tail was actually truncated").
struct RecoveryInfo {
  Lsn snapshot_lsn = 0;             // LSN covered by the loaded snapshot; 0 if none
  Lsn replayed_from = 0;            // first WAL record applied on top of it (0 if none)
  Lsn replayed_to = 0;              // last WAL record applied (0 if none)
  std::uint64_t truncated_bytes = 0;  // torn tail cut from the last segment
};

// Sees every command as it is appended to the log, with its LSN. The
// simulator uses it to check that recovery restores exactly a prefix of the
// log (invariant D2); a replica or a change feed could use it the same way.
class LogObserver {
 public:
  virtual ~LogObserver() = default;
  virtual void on_logged(Lsn lsn, const Command& command) = 0;
};

// The ledger plus its write-ahead log and snapshots (DESIGN.md §6).
//
// Protocol for the caller (the server, src/server/):
//  1. Call create_account() / transfer(). The command is applied in memory
//     and, if it changed state, its WAL record is buffered.
//  2. Note last_lsn() right after the call. The response must not be released
//     until durable_lsn() >= that value. This applies to every result, even
//     those that logged nothing (replays, rejections), because they can depend
//     on state that is not durable yet.
//  3. Call commit() to write and sync the buffered records (group commit).
//  4. Any status other than kOk from commit() / checkpoint() is fatal: stop
//     using this object and recover from disk. A failed sync is never retried
//     (DESIGN.md §6, "fsyncgate").
class DurableLedger {
 public:
  struct OpenResult {
    StoreStatus status = StoreStatus::kOk;
    std::string detail;  // what went wrong, when status != kOk
    RecoveryInfo info;
    std::unique_ptr<DurableLedger> ledger;  // non-null iff status == kOk
  };

  // Recovers the ledger from `disk`, or starts an empty one if the disk is
  // empty. On kOk, everything recovered is durable, even if it was read back
  // from an OS cache after a process crash.
  static OpenResult open(Disk& disk);

  Status create_account(const AccountSpec& spec);
  TransferResult transfer(const TransferRequest& req, Timestamp now);

  // Writes and syncs every buffered record.
  StoreStatus commit();

  // commit(), then saves a snapshot of the current state and starts a new WAL
  // segment, so older segments can be deleted and recovery need not replay them.
  StoreStatus checkpoint();

  Lsn last_lsn() const { return last_lsn_; }        // last record appended (maybe buffered)
  Lsn durable_lsn() const { return durable_lsn_; }  // last record known to be on stable storage
  Lsn snapshot_lsn() const { return snapshot_lsn_; }  // last record covered by the snapshot
  bool failed() const { return failed_; }
  const Ledger& ledger() const { return ledger_; }

  // Not owned; may be null. Called after each command is appended (buffered,
  // not yet durable).
  void set_observer(LogObserver* observer) { observer_ = observer; }

  DurableLedger(const DurableLedger&) = delete;
  DurableLedger& operator=(const DurableLedger&) = delete;

 private:
  DurableLedger(Disk& disk, Ledger ledger) : disk_(disk), ledger_(std::move(ledger)) {}

  void log(Command command);
  StoreStatus fail();

  Disk& disk_;
  Ledger ledger_;
  std::unique_ptr<File> active_;    // the segment being appended to
  Lsn active_first_lsn_ = 0;        // name of the active segment
  std::uint64_t active_size_ = 0;   // bytes in active_, excluding pending_
  std::vector<Lsn> segments_;       // every segment file, by first LSN; the active one last
  std::vector<std::byte> pending_;  // encoded records not yet written
  Lsn last_lsn_ = 0;
  Lsn durable_lsn_ = 0;
  Lsn snapshot_lsn_ = 0;
  bool failed_ = false;
  LogObserver* observer_ = nullptr;
};

}  // namespace ledger::storage
