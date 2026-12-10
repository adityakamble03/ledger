#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "env/disk.h"

namespace ledger {

// Production Disk: the files of one directory on the real filesystem.
//
//   POSIX:   pread/pwrite; sync() is fsync (F_FULLFSYNC on macOS, where plain
//            fsync does not flush the drive's cache); sync_namespace() fsyncs
//            the directory.
//   Windows: positioned ReadFile/WriteFile; sync() is FlushFileBuffers; rename
//            uses MOVEFILE_WRITE_THROUGH; sync_namespace() flushes a handle to
//            the directory. NTFS accepts that call, but Microsoft does not
//            document what it guarantees for directory entries (DESIGN.md §13).
//
// File names must be plain names (no separators): the Disk interface is flat.
class SystemDisk final : public Disk {
 public:
  // Uses the directory `path`, creating it if needed.
  static IoResult<std::unique_ptr<SystemDisk>> open_directory(const std::string& path);

  IoResult<std::unique_ptr<File>> open(std::string_view name, OpenMode mode) override;
  IoStatus rename(std::string_view from, std::string_view to) override;
  IoStatus remove(std::string_view name) override;
  IoStatus sync_namespace() override;
  IoResult<std::vector<std::string>> list() const override;  // regular files, sorted by name

  const std::string& path() const { return dir_; }

 private:
  explicit SystemDisk(std::string dir) : dir_(std::move(dir)) {}
  std::string full(std::string_view name) const;

  std::string dir_;
};

}  // namespace ledger
