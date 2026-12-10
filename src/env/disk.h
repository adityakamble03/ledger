#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ledger {

// Implementations:
//   simulation: sim::SimDisk (src/sim/sim_disk.*), which injects every fault below
//   production: SystemDisk   (src/env/system_disk.*), files in one directory

enum class IoStatus : std::uint8_t {
  kOk,
  kNotFound,
  kAlreadyExists,
  kIoError,
};

template <typename T>
struct IoResult {
  IoStatus status = IoStatus::kOk;
  T value{};

  bool ok() const { return status == IoStatus::kOk; }
};

// Durability is tracked per sector; a crash can tear a write at sector boundaries.
inline constexpr std::size_t kSectorSize = 512;

// A file: a resizable byte array addressed by offset.
//
// DURABILITY CONTRACT: what the simulator may do to callers, and therefore
// what callers must survive.
//  * write() is visible to later read()s at once but is NOT durable.
//  * sync() is the only durability barrier. Once it returns kOk, every write
//    and truncate issued before it survives a crash.
//  * On a crash, each write issued since the last successful sync() may be
//    lost, kept, or torn: some of its sectors kept and others not. If a write
//    extended the file, the new length may survive without the data, and
//    those sectors then read as zeros.
//  * After a process crash (no power loss), unsynced data may still be
//    readable, but it is still not durable.
//  * Data at rest can rot: read() may return bytes that differ from what was
//    written. Callers must checksum everything they read.
//  * Any call may fail with kIoError. After a failed sync(), what is durable is
//    unknown; never retry the sync, crash instead (DESIGN.md §6).
class File {
 public:
  virtual ~File() = default;

  // Reads up to out.size() bytes starting at `offset`. value = bytes read,
  // which is less than out.size() only at end of file.
  virtual IoResult<std::size_t> read(std::uint64_t offset, std::span<std::byte> out) = 0;

  // Writes `data` at `offset`, growing the file if needed (any gap reads as zeros).
  virtual IoStatus write(std::uint64_t offset, std::span<const std::byte> data) = 0;

  virtual IoStatus sync() = 0;

  // Sets the size of the file. Like write(), not durable until sync().
  virtual IoStatus truncate(std::uint64_t size) = 0;

  virtual std::uint64_t size() const = 0;
};

enum class OpenMode : std::uint8_t {
  kOpenExisting,  // kNotFound if absent
  kCreateNew,     // kAlreadyExists if present
  kOpenOrCreate,
};

// A flat namespace of named files: one directory.
//
// NAMESPACE CONTRACT: creating a file (via open), rename() and remove() are
// atomic and visible at once, but NOT durable until sync_namespace() returns kOk
// (the equivalent of fsync on the directory). After a crash, the namespace is as
// of the last successful sync_namespace(), plus some prefix (possibly empty) of
// the operations issued since.
class Disk {
 public:
  virtual ~Disk() = default;

  virtual IoResult<std::unique_ptr<File>> open(std::string_view name, OpenMode mode) = 0;

  // Atomically renames `from` to `to`, replacing `to` if it exists.
  virtual IoStatus rename(std::string_view from, std::string_view to) = 0;

  virtual IoStatus remove(std::string_view name) = 0;

  virtual IoStatus sync_namespace() = 0;

  // All file names, sorted, so callers never depend on directory order. It
  // can fail like any other call: a failed listing must never be mistaken
  // for an empty directory, or recovery would start an empty ledger.
  virtual IoResult<std::vector<std::string>> list() const = 0;
};

}  // namespace ledger
