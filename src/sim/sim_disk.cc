#include "sim/sim_disk.h"

#include <algorithm>
#include <cstring>

#include "common/assert.h"

namespace ledger::sim {

class SimFile final : public File {
 public:
  SimFile(SimDisk& disk, SimDisk::InodeId id, std::uint64_t generation)
      : disk_(disk), id_(id), generation_(generation) {}

  IoResult<std::size_t> read(std::uint64_t offset, std::span<std::byte> out) override {
    check();
    return disk_.file_read(id_, offset, out);
  }
  IoStatus write(std::uint64_t offset, std::span<const std::byte> data) override {
    check();
    return disk_.file_write(id_, offset, data);
  }
  IoStatus sync() override {
    check();
    return disk_.file_sync(id_);
  }
  IoStatus truncate(std::uint64_t size) override {
    check();
    return disk_.file_truncate(id_, size);
  }
  std::uint64_t size() const override {
    check();
    return disk_.file_size(id_);
  }

 private:
  // A handle from before a crash belongs to a process that no longer exists.
  void check() const { LEDGER_ASSERT(generation_ == disk_.generation_ && "handle used after a crash"); }

  SimDisk& disk_;
  SimDisk::InodeId id_;
  std::uint64_t generation_;
};

// ------------------------------------------------------------------ gates

bool SimDisk::mutation() {
  if (dead_) return false;
  if (die_at_ops_ && ops_ >= *die_at_ops_) {
    dead_ = true;
    return false;
  }
  ++ops_;
  return true;
}

// Draws from the RNG only when the fault is enabled, so that turning faults
// off leaves every other random decision in a run unchanged.
bool SimDisk::inject(std::uint64_t probability) const {
  return probability > 0 && rng_.chance(probability, Faults::kDenominator);
}

void SimDisk::die_after(std::uint64_t ops) { die_at_ops_ = ops_ + ops; }

// ------------------------------------------------------------- namespace

IoResult<std::unique_ptr<File>> SimDisk::open(std::string_view name, OpenMode mode) {
  if (!alive()) return {IoStatus::kIoError, nullptr};
  if (auto it = names_.find(name); it != names_.end()) {
    if (mode == OpenMode::kCreateNew) return {IoStatus::kAlreadyExists, nullptr};
    return {IoStatus::kOk, std::make_unique<SimFile>(*this, it->second, generation_)};
  }
  if (mode == OpenMode::kOpenExisting) return {IoStatus::kNotFound, nullptr};
  if (!mutation()) return {IoStatus::kIoError, nullptr};
  const InodeId id = next_inode_++;
  inodes_[id];
  names_.emplace(std::string(name), id);
  record_namespace_change();
  return {IoStatus::kOk, std::make_unique<SimFile>(*this, id, generation_)};
}

IoStatus SimDisk::rename(std::string_view from, std::string_view to) {
  if (!alive()) return IoStatus::kIoError;
  auto it = names_.find(from);
  if (it == names_.end()) return IoStatus::kNotFound;
  if (!mutation()) return IoStatus::kIoError;
  const InodeId id = it->second;
  names_.erase(it);
  names_.insert_or_assign(std::string(to), id);
  record_namespace_change();
  return IoStatus::kOk;
}

IoStatus SimDisk::remove(std::string_view name) {
  if (!alive()) return IoStatus::kIoError;
  auto it = names_.find(name);
  if (it == names_.end()) return IoStatus::kNotFound;
  if (!mutation()) return IoStatus::kIoError;
  names_.erase(it);
  record_namespace_change();
  return IoStatus::kOk;
}

IoStatus SimDisk::sync_namespace() {
  if (!mutation()) return IoStatus::kIoError;
  durable_names_ = names_;
  namespace_history_.clear();
  return IoStatus::kOk;
}

IoResult<std::vector<std::string>> SimDisk::list() const {
  if (!alive() || inject(faults_.read_error)) return {IoStatus::kIoError, {}};
  return {IoStatus::kOk, names()};
}

std::vector<std::string> SimDisk::names() const {
  std::vector<std::string> out;
  for (const auto& entry : names_) out.push_back(entry.first);  // std::map: already sorted
  return out;
}

// ------------------------------------------------------------------ files

IoResult<std::size_t> SimDisk::file_read(InodeId id, std::uint64_t offset,
                                         std::span<std::byte> out) {
  if (!alive() || inject(faults_.read_error)) return {IoStatus::kIoError, 0};
  const std::vector<std::byte>& data = inodes_.at(id).current;
  if (offset >= data.size()) return {IoStatus::kOk, 0};
  const std::size_t n = std::min(out.size(), static_cast<std::size_t>(data.size() - offset));
  std::memcpy(out.data(), data.data() + offset, n);
  return {IoStatus::kOk, n};
}

IoStatus SimDisk::file_write(InodeId id, std::uint64_t offset, std::span<const std::byte> data) {
  if (!mutation() || inject(faults_.write_error)) return IoStatus::kIoError;
  Inode& inode = inodes_.at(id);
  const std::uint64_t end = offset + data.size();
  if (inode.current.size() < end) inode.current.resize(static_cast<std::size_t>(end));
  std::memcpy(inode.current.data() + offset, data.data(), data.size());
  inode.pending.push_back(
      PendingOp{.is_truncate = false, .offset = offset, .data = {data.begin(), data.end()}});
  return IoStatus::kOk;
}

IoStatus SimDisk::file_truncate(InodeId id, std::uint64_t size) {
  if (!mutation()) return IoStatus::kIoError;
  Inode& inode = inodes_.at(id);
  inode.current.resize(static_cast<std::size_t>(size));
  inode.pending.push_back(PendingOp{.is_truncate = true, .offset = size});
  return IoStatus::kOk;
}

IoStatus SimDisk::file_sync(InodeId id) {
  if (!mutation()) return IoStatus::kIoError;
  Inode& inode = inodes_.at(id);
  if (inject(faults_.sync_error)) {
    // After a failed fsync the kernel may already have thrown away the dirty
    // pages, so the data silently reverts. Retrying the sync would "succeed".
    if (rng_.chance(1, 2)) {
      inode.current = inode.durable;
      inode.pending.clear();
    }
    return IoStatus::kIoError;
  }
  inode.durable = inode.current;
  inode.pending.clear();
  return IoStatus::kOk;
}

std::uint64_t SimDisk::file_size(InodeId id) const { return inodes_.at(id).current.size(); }

// ----------------------------------------------------------------- crashes

void SimDisk::process_crash() {
  invalidate_handles();
  dead_ = false;
  die_at_ops_.reset();
  // Nothing else: the OS page cache, and so every unsynced write, survives.
}

void SimDisk::power_loss() {
  invalidate_handles();
  dead_ = false;
  die_at_ops_.reset();

  // The namespace as of the last sync_namespace(), plus a random prefix of the
  // changes made since.
  const std::uint64_t kept = rng_.uniform(namespace_history_.size() + 1);
  names_ = kept == 0 ? durable_names_ : namespace_history_[static_cast<std::size_t>(kept - 1)];
  durable_names_ = names_;
  namespace_history_.clear();

  for (auto& entry : inodes_) apply_power_loss(entry.second);  // inode order: deterministic
  std::erase_if(inodes_, [this](const auto& entry) {
    return std::none_of(names_.begin(), names_.end(),
                        [&](const auto& name) { return name.second == entry.first; });
  });
}

void SimDisk::apply_power_loss(Inode& inode) {
  std::vector<std::byte> result = inode.durable;
  for (const PendingOp& op : inode.pending) {
    if (op.is_truncate) {
      if (rng_.chance(1, 2)) result.resize(static_cast<std::size_t>(op.offset));
      continue;
    }
    // Each unsynced write is lost, kept, or torn, with equal probability. A
    // torn write keeps a random subset of its sectors.
    enum { kLost, kKept, kTorn };
    const std::uint64_t mode = rng_.uniform(3);
    const std::uint64_t begin = op.offset;
    const std::uint64_t end = op.offset + op.data.size();
    for (std::uint64_t pos = begin; pos < end;) {
      const std::uint64_t sector_end = std::min<std::uint64_t>(end, (pos / kSectorSize + 1) * kSectorSize);
      const bool keep = mode == kKept || (mode == kTorn && rng_.chance(1, 2));
      if (keep) {
        if (result.size() < sector_end) result.resize(static_cast<std::size_t>(sector_end));
        std::memcpy(result.data() + pos, op.data.data() + (pos - begin),
                    static_cast<std::size_t>(sector_end - pos));
      } else if (result.size() < sector_end && rng_.chance(1, 4)) {
        // The file's new length reached the disk but this sector's data did not:
        // it reads back as zeros (seen in practice on XFS and ext4 writeback).
        result.resize(static_cast<std::size_t>(sector_end));
      }
      pos = sector_end;
    }
  }
  inode.current = result;
  inode.durable = std::move(result);
  inode.pending.clear();
}

void SimDisk::flip_bit(std::string_view name, std::uint64_t offset, unsigned bit) {
  LEDGER_ASSERT(bit < 8);
  auto it = names_.find(name);
  LEDGER_ASSERT(it != names_.end());
  Inode& inode = inodes_.at(it->second);
  LEDGER_ASSERT(offset < inode.durable.size());
  const auto mask = static_cast<std::byte>(1u << bit);
  inode.durable[static_cast<std::size_t>(offset)] ^= mask;
  if (offset < inode.current.size()) inode.current[static_cast<std::size_t>(offset)] ^= mask;
}

// -------------------------------------------------------------- inspection

bool SimDisk::has_unsynced_data() const {
  if (!namespace_history_.empty()) return true;
  return std::any_of(inodes_.begin(), inodes_.end(),
                     [](const auto& entry) { return !entry.second.pending.empty(); });
}

std::optional<std::vector<std::byte>> SimDisk::contents(std::string_view name) const {
  auto it = names_.find(name);
  if (it == names_.end()) return std::nullopt;
  return inodes_.at(it->second).current;
}

std::optional<std::uint64_t> SimDisk::durable_size(std::string_view name) const {
  auto it = names_.find(name);
  if (it == names_.end()) return std::nullopt;
  return inodes_.at(it->second).durable.size();
}

}  // namespace ledger::sim
