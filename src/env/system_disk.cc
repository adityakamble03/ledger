// Production implementation: one of the few files allowed to touch the real
// world (tools/check_determinism.py allows only src/env/system_*).
#include "env/system_disk.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ledger {
namespace {

bool is_plain_name(std::string_view name) {
  return !name.empty() && name != "." && name != ".." && name.find_first_of("/\\:") == std::string_view::npos;
}

#ifdef _WIN32

std::wstring widen(const std::string& s) { return std::filesystem::path(s).wstring(); }

IoStatus from_error(DWORD error) {
  switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND: return IoStatus::kNotFound;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return IoStatus::kAlreadyExists;
    default: return IoStatus::kIoError;
  }
}

OVERLAPPED at(std::uint64_t offset) {
  OVERLAPPED o{};
  o.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
  o.OffsetHigh = static_cast<DWORD>(offset >> 32);
  return o;
}

constexpr std::size_t kMaxChunk = 1u << 30;  // ReadFile/WriteFile take a DWORD length

class SystemFile final : public File {
 public:
  explicit SystemFile(HANDLE h) : h_(h) {}
  ~SystemFile() override { CloseHandle(h_); }
  SystemFile(const SystemFile&) = delete;
  SystemFile& operator=(const SystemFile&) = delete;

  IoResult<std::size_t> read(std::uint64_t offset, std::span<std::byte> out) override {
    std::size_t done = 0;
    while (done < out.size()) {
      OVERLAPPED o = at(offset + done);
      DWORD got = 0;
      const auto want = static_cast<DWORD>(std::min(out.size() - done, kMaxChunk));
      if (!ReadFile(h_, out.data() + done, want, &got, &o)) {
        if (GetLastError() == ERROR_HANDLE_EOF) break;
        return {IoStatus::kIoError, done};
      }
      if (got == 0) break;  // end of file
      done += got;
    }
    return {IoStatus::kOk, done};
  }

  IoStatus write(std::uint64_t offset, std::span<const std::byte> data) override {
    std::size_t done = 0;
    while (done < data.size()) {
      OVERLAPPED o = at(offset + done);
      DWORD wrote = 0;
      const auto want = static_cast<DWORD>(std::min(data.size() - done, kMaxChunk));
      if (!WriteFile(h_, data.data() + done, want, &wrote, &o) || wrote == 0) return IoStatus::kIoError;
      done += wrote;
    }
    return IoStatus::kOk;
  }

  IoStatus sync() override { return FlushFileBuffers(h_) ? IoStatus::kOk : IoStatus::kIoError; }

  IoStatus truncate(std::uint64_t size) override {
    FILE_END_OF_FILE_INFO info{};
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(h_, FileEndOfFileInfo, &info, sizeof info) ? IoStatus::kOk
                                                                                 : IoStatus::kIoError;
  }

  std::uint64_t size() const override {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h_, &size)) return 0;
    return static_cast<std::uint64_t>(size.QuadPart);
  }

 private:
  HANDLE h_;
};

#else  // POSIX

IoStatus from_errno(int error) {
  switch (error) {
    case ENOENT: return IoStatus::kNotFound;
    case EEXIST: return IoStatus::kAlreadyExists;
    default: return IoStatus::kIoError;
  }
}

int full_sync(int fd) {
#ifdef __APPLE__
  // On macOS fsync() reaches the drive but not through its cache.
  if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
#endif
  return fsync(fd);
}

class SystemFile final : public File {
 public:
  explicit SystemFile(int fd) : fd_(fd) {}
  ~SystemFile() override { close(fd_); }
  SystemFile(const SystemFile&) = delete;
  SystemFile& operator=(const SystemFile&) = delete;

  IoResult<std::size_t> read(std::uint64_t offset, std::span<std::byte> out) override {
    std::size_t done = 0;
    while (done < out.size()) {
      const ssize_t n = pread(fd_, out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) return {IoStatus::kIoError, done};
      if (n == 0) break;  // end of file
      done += static_cast<std::size_t>(n);
    }
    return {IoStatus::kOk, done};
  }

  IoStatus write(std::uint64_t offset, std::span<const std::byte> data) override {
    std::size_t done = 0;
    while (done < data.size()) {
      const ssize_t n = pwrite(fd_, data.data() + done, data.size() - done, static_cast<off_t>(offset + done));
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return IoStatus::kIoError;
      done += static_cast<std::size_t>(n);
    }
    return IoStatus::kOk;
  }

  // Never retried, even on EINTR: after a failed fsync the dirty pages may
  // already be gone (DESIGN.md §6.4).
  IoStatus sync() override { return full_sync(fd_) == 0 ? IoStatus::kOk : IoStatus::kIoError; }

  IoStatus truncate(std::uint64_t size) override {
    return ftruncate(fd_, static_cast<off_t>(size)) == 0 ? IoStatus::kOk : IoStatus::kIoError;
  }

  std::uint64_t size() const override {
    struct stat st {};
    if (fstat(fd_, &st) != 0) return 0;
    return static_cast<std::uint64_t>(st.st_size);
  }

 private:
  int fd_;
};

#endif

}  // namespace

IoResult<std::unique_ptr<SystemDisk>> SystemDisk::open_directory(const std::string& path) {
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  if (ec || !std::filesystem::is_directory(path, ec)) return {IoStatus::kIoError, nullptr};
  return {IoStatus::kOk, std::unique_ptr<SystemDisk>(new SystemDisk(path))};
}

std::string SystemDisk::full(std::string_view name) const {
  return (std::filesystem::path(dir_) / std::filesystem::path(std::string(name))).string();
}

IoResult<std::unique_ptr<File>> SystemDisk::open(std::string_view name, OpenMode mode) {
  if (!is_plain_name(name)) return {IoStatus::kIoError, nullptr};
#ifdef _WIN32
  DWORD disposition = OPEN_EXISTING;
  if (mode == OpenMode::kCreateNew) disposition = CREATE_NEW;
  if (mode == OpenMode::kOpenOrCreate) disposition = OPEN_ALWAYS;
  // FILE_SHARE_DELETE: a file may be renamed or removed while open, as on POSIX.
  HANDLE h = CreateFileW(widen(full(name)).c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disposition,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return {from_error(GetLastError()), nullptr};
  return {IoStatus::kOk, std::make_unique<SystemFile>(h)};
#else
  int flags = O_RDWR | O_CLOEXEC;
  if (mode == OpenMode::kCreateNew) flags |= O_CREAT | O_EXCL;
  if (mode == OpenMode::kOpenOrCreate) flags |= O_CREAT;
  const int fd = ::open(full(name).c_str(), flags, 0644);
  if (fd < 0) return {from_errno(errno), nullptr};
  return {IoStatus::kOk, std::make_unique<SystemFile>(fd)};
#endif
}

IoStatus SystemDisk::rename(std::string_view from, std::string_view to) {
  if (!is_plain_name(from) || !is_plain_name(to)) return IoStatus::kIoError;
#ifdef _WIN32
  if (MoveFileExW(widen(full(from)).c_str(), widen(full(to)).c_str(),
                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return IoStatus::kOk;
  }
  return from_error(GetLastError());
#else
  return ::rename(full(from).c_str(), full(to).c_str()) == 0 ? IoStatus::kOk : from_errno(errno);
#endif
}

IoStatus SystemDisk::remove(std::string_view name) {
  if (!is_plain_name(name)) return IoStatus::kIoError;
#ifdef _WIN32
  return DeleteFileW(widen(full(name)).c_str()) ? IoStatus::kOk : from_error(GetLastError());
#else
  return ::unlink(full(name).c_str()) == 0 ? IoStatus::kOk : from_errno(errno);
#endif
}

IoStatus SystemDisk::sync_namespace() {
#ifdef _WIN32
  HANDLE h = CreateFileW(widen(dir_).c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return IoStatus::kIoError;
  const bool ok = FlushFileBuffers(h);
  CloseHandle(h);
  return ok ? IoStatus::kOk : IoStatus::kIoError;
#else
  const int fd = ::open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return IoStatus::kIoError;
  const int rc = full_sync(fd);
  close(fd);
  return rc == 0 ? IoStatus::kOk : IoStatus::kIoError;
#endif
}

IoResult<std::vector<std::string>> SystemDisk::list() const {
  std::vector<std::string> names;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(dir_, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code type_ec;
    const bool regular = it->is_regular_file(type_ec);
    if (type_ec) return {IoStatus::kIoError, {}};
    if (regular) names.push_back(it->path().filename().string());
  }
  if (ec) return {IoStatus::kIoError, {}};
  std::sort(names.begin(), names.end());
  return {IoStatus::kOk, std::move(names)};
}

}  // namespace ledger
