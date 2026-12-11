#include "storage/durable_ledger.h"

#include <algorithm>
#include <utility>

#include "common/assert.h"
#include "common/planted_bugs.h"
#include "core/invariants.h"
#include "storage/snapshot.h"

namespace ledger::storage {
namespace {

IoResult<std::vector<std::byte>> read_all(File& file) {
  std::vector<std::byte> data(static_cast<std::size_t>(file.size()));
  std::size_t done = 0;
  while (done < data.size()) {
    IoResult<std::size_t> r = file.read(done, std::span(data).subspan(done));
    if (!r.ok()) return {r.status, {}};
    if (r.value == 0) break;  // shorter than size() said: keep what we have
    done += r.value;
  }
  data.resize(done);
  return {IoStatus::kOk, std::move(data)};
}

// Re-executes a logged command. Only commands that changed state are logged,
// so replay must change state too; anything else means the log and the
// snapshot disagree.
bool replay(Ledger& ledger, const Command& command) {
  if (const auto* c = std::get_if<CreateAccountCommand>(&command)) {
    return ledger.create_account(c->spec) == Status::kOk;
  }
  const auto& t = std::get<TransferCommand>(command);
  return changed_state(ledger.transfer(t.request, t.now));
}

bool contains(const std::vector<std::string>& names, std::string_view name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

}  // namespace

const char* to_string(StoreStatus s) {
  switch (s) {
    case StoreStatus::kOk: return "kOk";
    case StoreStatus::kIoError: return "kIoError";
    case StoreStatus::kCorrupt: return "kCorrupt";
  }
  return "<unknown StoreStatus>";
}

// Recovery (DESIGN.md §6):
//  1. Load the snapshot, if any; verify its checksum and the ledger invariants.
//  2. Replay WAL segments after the snapshot, checking LSN continuity.
//  3. At the first unreadable record in the last segment, decide whether it is
//     a torn tail (truncate) or damaged synced data (fail-stop), using the
//     durable_lsn that later intact records carry.
//  4. Sync everything kept, so that state read back from an OS cache after a
//     process crash is truly durable before anyone relies on it.
DurableLedger::OpenResult DurableLedger::open(Disk& disk) {
  OpenResult out;
  auto stop = [&out](StoreStatus status, std::string detail) {
    out.status = status;
    out.detail = std::move(detail);
    out.ledger.reset();
    return std::move(out);
  };
  auto io_error = [&stop](const std::string& what) { return stop(StoreStatus::kIoError, what); };
  auto corrupt = [&stop](const std::string& what) { return stop(StoreStatus::kCorrupt, what); };

  IoResult<std::vector<std::string>> listed = disk.list();
  if (!listed.ok()) return io_error("cannot list the disk");
  const std::vector<std::string> names = std::move(listed.value);

  // ---- 1. Snapshot.
  LedgerState state;
  Lsn covered = 0;
  if (contains(names, kSnapshotName)) {
    IoResult<std::unique_ptr<File>> file = disk.open(kSnapshotName, OpenMode::kOpenExisting);
    if (!file.ok()) return io_error("cannot open snapshot");
    IoResult<std::vector<std::byte>> bytes = read_all(*file.value);
    if (!bytes.ok()) return io_error("cannot read snapshot");
    std::optional<DecodedSnapshot> snapshot = decode_snapshot(bytes.value);
    if (!snapshot) return corrupt("snapshot fails its checksum or does not decode");
    if (const std::vector<Violation> v = check_invariants(snapshot->state); !v.empty()) {
      return corrupt("snapshot violates ledger invariants:\n" + format_violations(v));
    }
    state = std::move(snapshot->state);
    covered = snapshot->covered_lsn;
  }
  out.info.snapshot_lsn = covered;

  // ---- 2. WAL segments, in LSN order. A segment whose successor starts at or
  // before covered + 1 holds only records the snapshot already reflects; skip
  // it (the next checkpoint deletes it).
  std::vector<Lsn> segments;
  for (const std::string& name : names) {
    if (std::optional<Lsn> first = parse_segment_name(name)) segments.push_back(*first);
  }
  // Planted bug B4: trust list()'s order, which is the order of the names.
  // Correct only while names sort like numbers, which needs zero-padding.
  if (!LEDGER_PLANTED(kUnpaddedSegmentNames)) std::sort(segments.begin(), segments.end());
  std::size_t first_relevant = 0;
  while (first_relevant + 1 < segments.size() && segments[first_relevant + 1] <= covered + 1) {
    ++first_relevant;
  }
  if (!segments.empty() && segments[first_relevant] > covered + 1) {
    return corrupt("the WAL starts at lsn " + std::to_string(segments[first_relevant]) +
                   " but the snapshot covers only up to " + std::to_string(covered) +
                   ": records are missing");
  }

  std::unique_ptr<DurableLedger> db(new DurableLedger(disk, Ledger(std::move(state))));
  Lsn expect = segments.empty() ? covered + 1 : segments[first_relevant];
  Lsn claimed_durable = 0;

  for (std::size_t i = first_relevant; i < segments.size(); ++i) {
    const std::string name = segment_name(segments[i]);
    const bool last = i + 1 == segments.size();
    if (segments[i] != expect) {
      return corrupt(name + " should start at lsn " + std::to_string(expect));
    }
    IoResult<std::unique_ptr<File>> file = disk.open(name, OpenMode::kOpenExisting);
    if (!file.ok()) return io_error("cannot open " + name);
    IoResult<std::vector<std::byte>> bytes = read_all(*file.value);
    if (!bytes.ok()) return io_error("cannot read " + name);
    const std::vector<std::byte>& data = bytes.value;

    std::size_t offset = 0;
    while (offset < data.size()) {
      std::optional<ParsedRecord> parsed = parse_record(data, offset);
      if (!parsed || parsed->record.lsn != expect) break;
      const WalRecord& record = parsed->record;
      // Planted bug B7 (held out, DESIGN.md §8.1): `>=` for `>`, so the last
      // record the snapshot already reflects is applied a second time.
      if (record.lsn > covered || (LEDGER_PLANTED(kReplayCoveredRecord) && record.lsn == covered)) {
        if (!replay(db->ledger_, record.command)) {
          return corrupt(name + ": replaying lsn " + std::to_string(record.lsn) +
                         " did not reproduce its original effect");
        }
        if (out.info.replayed_from == 0) out.info.replayed_from = record.lsn;
        out.info.replayed_to = record.lsn;
      }
      claimed_durable = std::max(claimed_durable, record.durable_lsn);
      offset += parsed->size;
      ++expect;
    }

    if (offset < data.size()) {
      if (!last) {
        return corrupt(name + ": unreadable record at offset " + std::to_string(offset) +
                       " in a sealed segment");
      }
      // Torn write or damaged synced data? Only a record written after a sync
      // can vouch for it. If an intact later record says lsn `expect` was
      // already durable, the unreadable bytes were synced data: refuse to start
      // rather than silently drop acknowledged transfers (invariant D3).
      for (std::size_t o = offset + 1; o < data.size(); ++o) {
        std::optional<ParsedRecord> later = parse_record(data, o);
        if (later && later->record.lsn > expect && later->record.durable_lsn >= expect) {
          return corrupt(name + ": lsn " + std::to_string(expect) + " at offset " +
                         std::to_string(offset) + " is unreadable, but intact lsn " +
                         std::to_string(later->record.lsn) + " says lsns up to " +
                         std::to_string(later->record.durable_lsn) + " were durable");
        }
      }
      // A torn tail: never synced, so never acknowledged. Cut it off before
      // appending, or new records would land after garbage.
      if (file.value->truncate(offset) != IoStatus::kOk) return io_error("cannot truncate " + name);
      out.info.truncated_bytes = data.size() - offset;
    }

    // What we kept may have come from an OS cache after a process crash, never
    // synced. Make it durable now, before retries are acknowledged against it.
    if (file.value->sync() != IoStatus::kOk) return io_error("cannot sync " + name);
    if (last) {
      db->active_ = std::move(file.value);
      db->active_first_lsn_ = segments[i];
      db->active_size_ = offset;
    }
  }

  const Lsn log_last = expect - 1;
  if (log_last < covered) {
    return corrupt("the snapshot covers lsn " + std::to_string(covered) +
                   " but the WAL ends at lsn " + std::to_string(log_last));
  }
  if (claimed_durable > log_last) {
    return corrupt("records say lsns up to " + std::to_string(claimed_durable) +
                   " were durable but the WAL ends at lsn " + std::to_string(log_last));
  }

  if (segments.empty()) {
    const Lsn first = covered + 1;
    IoResult<std::unique_ptr<File>> file = disk.open(segment_name(first), OpenMode::kCreateNew);
    if (!file.ok()) return io_error("cannot create " + segment_name(first));
    db->active_ = std::move(file.value);
    db->active_first_lsn_ = first;
    db->active_size_ = 0;
    segments.push_back(first);
  }
  // Also makes the snapshot's and the segments' names durable.
  if (disk.sync_namespace() != IoStatus::kOk) return io_error("cannot sync the namespace");

  db->segments_ = std::move(segments);  // skipped ones included, so checkpoint() deletes them
  db->last_lsn_ = log_last;
  db->durable_lsn_ = log_last;
  db->snapshot_lsn_ = covered;
  out.ledger = std::move(db);
  return out;
}

Status DurableLedger::create_account(const AccountSpec& spec) {
  LEDGER_ASSERT(!failed_);
  const Status status = ledger_.create_account(spec);
  if (status == Status::kOk) log(CreateAccountCommand{.spec = spec});
  return status;
}

TransferResult DurableLedger::transfer(const TransferRequest& req, Timestamp now) {
  LEDGER_ASSERT(!failed_);
  const TransferResult result = ledger_.transfer(req, now);
  if (changed_state(result)) log(TransferCommand{.request = req, .now = now});
  return result;
}

void DurableLedger::log(Command command) {
  ++last_lsn_;
  if (observer_ != nullptr) observer_->on_logged(last_lsn_, command);
  append_record(pending_,
                WalRecord{.lsn = last_lsn_, .durable_lsn = durable_lsn_, .command = std::move(command)});
}

StoreStatus DurableLedger::fail() {
  failed_ = true;
  return StoreStatus::kIoError;
}

StoreStatus DurableLedger::commit() {
  if (failed_) return StoreStatus::kIoError;
  if (pending_.empty()) return StoreStatus::kOk;
  if (active_->write(active_size_, pending_) != IoStatus::kOk) return fail();
  IoStatus synced = active_->sync();
  // Planted bug B3 (DESIGN.md §8.1), "fsyncgate": retry a failed fsync and
  // trust the retry. After a failed fsync the kernel may already have dropped
  // the dirty pages; the retry then succeeds with nothing to write.
  if (synced != IoStatus::kOk && LEDGER_PLANTED(kRetryFailedSync)) synced = active_->sync();
  if (synced != IoStatus::kOk) return fail();
  active_size_ += pending_.size();
  pending_.clear();
  durable_lsn_ = last_lsn_;
  return StoreStatus::kOk;
}

// Order matters. The snapshot must be durable under its final name before any
// segment it replaces is deleted:
//   write snapshot.tmp -> sync -> rename to snapshot -> create next segment
//   -> sync_namespace -> delete older segments.
StoreStatus DurableLedger::checkpoint() {
  if (commit() != StoreStatus::kOk) return StoreStatus::kIoError;
  const bool snapshot_current = snapshot_lsn_ == last_lsn_;
  if (snapshot_current && segments_.size() == 1) return StoreStatus::kOk;  // nothing to do

  if (!snapshot_current) {
    const std::vector<std::byte> bytes = encode_snapshot(ledger_.state(), last_lsn_);
    IoResult<std::unique_ptr<File>> tmp = disk_.open(kSnapshotTmpName, OpenMode::kOpenOrCreate);
    if (!tmp.ok()) return fail();
    if (tmp.value->truncate(0) != IoStatus::kOk) return fail();
    if (tmp.value->write(0, bytes) != IoStatus::kOk) return fail();
    if (tmp.value->sync() != IoStatus::kOk) return fail();
    if (disk_.rename(kSnapshotTmpName, kSnapshotName) != IoStatus::kOk) return fail();
  }
  // Start a fresh segment, unless the active one is still empty (in which case
  // it already starts at last_lsn_ + 1).
  if (active_first_lsn_ != last_lsn_ + 1) {
    IoResult<std::unique_ptr<File>> next =
        disk_.open(segment_name(last_lsn_ + 1), OpenMode::kCreateNew);
    if (!next.ok()) return fail();
    active_ = std::move(next.value);
    active_first_lsn_ = last_lsn_ + 1;
    active_size_ = 0;
    segments_.push_back(active_first_lsn_);
  }
  // One barrier makes the rename and the new segment durable together.
  if (disk_.sync_namespace() != IoStatus::kOk) return fail();
  snapshot_lsn_ = last_lsn_;

  // Older segments are now redundant. Deleting them need not be durable: if a
  // crash brings one back, recovery skips it.
  for (Lsn first : segments_) {
    if (first == active_first_lsn_) continue;
    if (disk_.remove(segment_name(first)) != IoStatus::kOk) return fail();
  }
  segments_ = {active_first_lsn_};
  return StoreStatus::kOk;
}

}  // namespace ledger::storage
