#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "env/disk.h"
#include "env/random.h"

namespace ledger::sim {

// An in-memory disk that does to its caller everything the Disk contract
// (env/disk.h) allows, driven by a seeded Random so every run is replayable:
//
//  * power_loss(): each write since the file's last sync() is lost, kept, or
//    torn at kSectorSize boundaries. Where a lost sector had extended the
//    file, the new length may survive anyway, so the sector reads as zeros.
//    Each unsynced truncate is lost or kept. The namespace reverts to its last
//    sync_namespace() plus a random prefix of later create/rename/remove
//    operations.
//  * process_crash(): the process dies but the OS page cache survives. Unsynced
//    data stays readable, and stays NOT durable, so a later power_loss() can
//    still lose it.
//  * die_after(n): after n more mutating operations, every call fails with
//    kIoError until a crash. This is how a test crashes "at every write and
//    sync boundary".
//  * Faults: random kIoError on read, write or sync. A failed sync may also drop
//    the dirty data from the page cache (PostgreSQL's "fsyncgate" behaviour),
//    so code that retries a failed sync and carries on loses data.
//  * flip_bit(): persistent bit rot in stored data.
//
// File handles opened before a crash are dead: using one is a test bug and
// fails a LEDGER_ASSERT.
class SimDisk final : public Disk {
 public:
  // Fault probabilities, as numerator / kDenominator per call.
  struct Faults {
    static constexpr std::uint64_t kDenominator = 1'000'000;
    std::uint64_t read_error = 0;
    std::uint64_t write_error = 0;
    std::uint64_t sync_error = 0;
  };

  explicit SimDisk(Random& rng) : rng_(rng) {}

  // Disk
  IoResult<std::unique_ptr<File>> open(std::string_view name, OpenMode mode) override;
  IoStatus rename(std::string_view from, std::string_view to) override;
  IoStatus remove(std::string_view name) override;
  IoStatus sync_namespace() override;
  IoResult<std::vector<std::string>> list() const override;

  // Fault injection
  void set_faults(const Faults& faults) { faults_ = faults; }
  void die_after(std::uint64_t ops);
  // Cancels a pending die_after(). Does not revive a disk that already died:
  // only a crash does that.
  void stay_alive() { die_at_ops_.reset(); }
  bool dead() const { return dead_; }
  void process_crash();
  void power_loss();
  void flip_bit(std::string_view name, std::uint64_t offset, unsigned bit);

  // Inspection
  std::uint64_t mutating_ops() const { return ops_; }  // successful mutating calls so far
  bool has_unsynced_data() const;                      // any file or namespace change not yet durable
  std::optional<std::vector<std::byte>> contents(std::string_view name) const;  // as a reader sees it
  std::optional<std::uint64_t> durable_size(std::string_view name) const;     // bytes that survive power loss
  std::vector<std::string> names() const;  // like list(), but never fails: for tests and the simulator

 private:
  friend class SimFile;
  using InodeId = std::uint64_t;
  using Namespace = std::map<std::string, InodeId, std::less<>>;

  struct PendingOp {
    bool is_truncate = false;
    std::uint64_t offset = 0;  // write offset, or the new size for a truncate
    std::vector<std::byte> data{};
  };
  struct Inode {
    std::vector<std::byte> current;  // what reads see (the page cache)
    std::vector<std::byte> durable;  // what is guaranteed to survive power loss
    std::vector<PendingOp> pending;  // operations since the last sync, in order
  };

  // Per-call gates: alive() for every call, mutation() for calls that change
  // state (counts toward die_after).
  bool alive() const { return !dead_; }
  bool mutation();
  bool inject(std::uint64_t probability) const;
  void invalidate_handles() { ++generation_; }
  void record_namespace_change() { namespace_history_.push_back(names_); }
  void apply_power_loss(Inode& inode);

  // File operations, called by SimFile.
  IoResult<std::size_t> file_read(InodeId id, std::uint64_t offset, std::span<std::byte> out);
  IoStatus file_write(InodeId id, std::uint64_t offset, std::span<const std::byte> data);
  IoStatus file_truncate(InodeId id, std::uint64_t size);
  IoStatus file_sync(InodeId id);
  std::uint64_t file_size(InodeId id) const;

  Random& rng_;
  Faults faults_;
  std::map<InodeId, Inode> inodes_;
  InodeId next_inode_ = 1;
  Namespace names_;                           // current
  Namespace durable_names_;                   // as of the last sync_namespace()
  std::vector<Namespace> namespace_history_;  // names_ after each later namespace change
  std::uint64_t generation_ = 0;              // bumped by crashes; stale handles die
  std::uint64_t ops_ = 0;
  std::optional<std::uint64_t> die_at_ops_;
  bool dead_ = false;
};

}  // namespace ledger::sim
