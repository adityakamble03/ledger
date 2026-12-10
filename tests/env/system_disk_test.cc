// The Disk contract (env/disk.h), checked against both implementations: the
// production SystemDisk on a real temporary directory, and SimDisk with no
// faults. If they disagree on ordinary behaviour, the simulator tests the
// wrong thing.
#include "env/system_disk.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "core/invariants.h"
#include "env/random.h"
#include "sim/sim_disk.h"
#include "storage/durable_ledger.h"
#include "storage/wal.h"

namespace ledger {
namespace {

std::vector<std::byte> bytes(const std::string& s) {
  std::vector<std::byte> out;
  for (char c : s) out.push_back(static_cast<std::byte>(c));
  return out;
}

std::string read_all(File& f) {
  std::vector<std::byte> buf(static_cast<std::size_t>(f.size()));
  const IoResult<std::size_t> r = f.read(0, buf);
  EXPECT_TRUE(r.ok());
  std::string s;
  for (std::size_t i = 0; i < r.value; ++i) s.push_back(static_cast<char>(buf[i]));
  return s;
}

std::filesystem::path temp_dir() {
  const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
  std::string name = std::string("ledger-test-") + info->test_suite_name() + "-" + info->name();
  for (char& c : name) {
    if (c == '/') c = '_';
  }
  return std::filesystem::temp_directory_path() / name;
}

enum class Kind { kSystem, kSim };

class DiskContractTest : public ::testing::TestWithParam<Kind> {
 protected:
  void SetUp() override {
    dir_ = temp_dir();
    std::filesystem::remove_all(dir_);
    if (GetParam() == Kind::kSystem) {
      IoResult<std::unique_ptr<SystemDisk>> d = SystemDisk::open_directory(dir_.string());
      ASSERT_TRUE(d.ok());
      disk_ = std::move(d.value);
    } else {
      disk_ = std::make_unique<sim::SimDisk>(rng_);
    }
  }
  void TearDown() override {
    disk_.reset();
    std::filesystem::remove_all(dir_);
  }
  std::unique_ptr<File> create(const std::string& name, const std::string& content) {
    IoResult<std::unique_ptr<File>> f = disk_->open(name, OpenMode::kCreateNew);
    EXPECT_TRUE(f.ok());
    EXPECT_EQ(f.value->write(0, bytes(content)), IoStatus::kOk);
    EXPECT_EQ(f.value->sync(), IoStatus::kOk);
    return std::move(f.value);
  }

  Xoshiro256 rng_{1};
  std::filesystem::path dir_;
  std::unique_ptr<Disk> disk_;
};

TEST_P(DiskContractTest, OpenModes) {
  EXPECT_EQ(disk_->open("f", OpenMode::kOpenExisting).status, IoStatus::kNotFound);
  EXPECT_TRUE(disk_->open("f", OpenMode::kCreateNew).ok());
  EXPECT_EQ(disk_->open("f", OpenMode::kCreateNew).status, IoStatus::kAlreadyExists);
  EXPECT_TRUE(disk_->open("f", OpenMode::kOpenExisting).ok());
  EXPECT_TRUE(disk_->open("f", OpenMode::kOpenOrCreate).ok());
  EXPECT_TRUE(disk_->open("g", OpenMode::kOpenOrCreate).ok());
}

TEST_P(DiskContractTest, WritesAtOffsetsReadsAndSizes) {
  std::unique_ptr<File> f = disk_->open("f", OpenMode::kCreateNew).value;
  ASSERT_EQ(f->write(0, bytes("hello")), IoStatus::kOk);
  ASSERT_EQ(f->write(8, bytes("xy")), IoStatus::kOk);  // leaves a 3-byte hole
  EXPECT_EQ(f->size(), 10u);
  EXPECT_EQ(read_all(*f), std::string("hello\0\0\0xy", 10));

  std::vector<std::byte> out(4);
  const IoResult<std::size_t> tail = f->read(8, out);  // shorter than asked: end of file
  EXPECT_EQ(tail.status, IoStatus::kOk);
  EXPECT_EQ(tail.value, 2u);
  EXPECT_EQ(f->read(100, out).value, 0u);
  EXPECT_EQ(f->sync(), IoStatus::kOk);
}

TEST_P(DiskContractTest, TruncateShrinksAndExtends) {
  std::unique_ptr<File> f = create("f", "abcdef");
  ASSERT_EQ(f->truncate(3), IoStatus::kOk);
  EXPECT_EQ(read_all(*f), "abc");
  ASSERT_EQ(f->truncate(5), IoStatus::kOk);
  EXPECT_EQ(read_all(*f), std::string("abc\0\0", 5));
}

TEST_P(DiskContractTest, RenameReplacesTheTarget) {
  create("a", "new");
  create("b", "old");
  ASSERT_EQ(disk_->rename("a", "b"), IoStatus::kOk);
  EXPECT_EQ(disk_->open("a", OpenMode::kOpenExisting).status, IoStatus::kNotFound);
  EXPECT_EQ(read_all(*disk_->open("b", OpenMode::kOpenExisting).value), "new");
  EXPECT_EQ(disk_->rename("missing", "c"), IoStatus::kNotFound);
  EXPECT_EQ(disk_->sync_namespace(), IoStatus::kOk);
}

TEST_P(DiskContractTest, ARenameOrRemoveWorksWhileTheFileIsOpen) {
  std::unique_ptr<File> open_handle = create("tmp", "data");
  EXPECT_EQ(disk_->rename("tmp", "final"), IoStatus::kOk);
  std::unique_ptr<File> other = create("doomed", "x");
  EXPECT_EQ(disk_->remove("doomed"), IoStatus::kOk);
}

TEST_P(DiskContractTest, ListIsSortedAndRemoveForgets) {
  create("b", "1");
  create("a", "2");
  create("c", "3");
  EXPECT_EQ(disk_->list().value, (std::vector<std::string>{"a", "b", "c"}));
  ASSERT_EQ(disk_->remove("b"), IoStatus::kOk);
  EXPECT_EQ(disk_->list().value, (std::vector<std::string>{"a", "c"}));
  EXPECT_EQ(disk_->remove("b"), IoStatus::kNotFound);
}

TEST_P(DiskContractTest, DurableLedgerRoundTrip) {
  {
    storage::DurableLedger::OpenResult r = storage::DurableLedger::open(*disk_);
    ASSERT_EQ(r.status, storage::StoreStatus::kOk) << r.detail;
    storage::DurableLedger& db = *r.ledger;
    ASSERT_EQ(db.create_account({.id = 1, .currency = currency::kUSD, .allow_negative = true}), Status::kOk);
    ASSERT_EQ(db.create_account({.id = 2, .currency = currency::kUSD}), Status::kOk);
    for (std::uint64_t k = 1; k <= 20; ++k) {
      const TransferRequest t{.key = {.hi = 1, .lo = k}, .debit_account = 1, .credit_account = 2,
                              .amount = static_cast<Amount>(k), .currency = currency::kUSD};
      ASSERT_EQ(db.transfer(t, static_cast<Timestamp>(1000 + k)).status, Status::kOk);
      if (k == 10) {
        ASSERT_EQ(db.checkpoint(), storage::StoreStatus::kOk);
      }
    }
    ASSERT_EQ(db.commit(), storage::StoreStatus::kOk);
  }
  storage::DurableLedger::OpenResult again = storage::DurableLedger::open(*disk_);
  ASSERT_EQ(again.status, storage::StoreStatus::kOk) << again.detail;
  EXPECT_EQ(again.info.snapshot_lsn, 12u);
  EXPECT_EQ(again.ledger->last_lsn(), 22u);
  EXPECT_EQ(again.ledger->ledger().find_account(2)->balance(), 210);
  EXPECT_TRUE(check_invariants(again.ledger->ledger().state()).empty());
}

INSTANTIATE_TEST_SUITE_P(BothDisks, DiskContractTest, ::testing::Values(Kind::kSystem, Kind::kSim),
                         [](const ::testing::TestParamInfo<Kind>& p) {
                           return std::string(p.param == Kind::kSystem ? "SystemDisk" : "SimDisk");
                         });

// SystemDisk only: what another process (or a previous run) left on the
// real filesystem.
TEST(SystemDiskTest, DataSurvivesANewInstanceOnTheSameDirectory) {
  const std::filesystem::path dir = temp_dir();
  std::filesystem::remove_all(dir);
  {
    std::unique_ptr<SystemDisk> disk = SystemDisk::open_directory(dir.string()).value;
    std::unique_ptr<File> f = disk->open("f", OpenMode::kCreateNew).value;
    ASSERT_EQ(f->write(0, bytes("persisted")), IoStatus::kOk);
    ASSERT_EQ(f->sync(), IoStatus::kOk);
    ASSERT_EQ(disk->sync_namespace(), IoStatus::kOk);
  }
  std::unique_ptr<SystemDisk> disk = SystemDisk::open_directory(dir.string()).value;
  EXPECT_EQ(read_all(*disk->open("f", OpenMode::kOpenExisting).value), "persisted");
  disk.reset();
  std::filesystem::remove_all(dir);
}

// A torn tail on a real file: garbage appended after the last record, as a
// crash mid-write could leave. Recovery must cut it off with a real truncate.
TEST(SystemDiskTest, RecoveryTruncatesATornTailInARealFile) {
  const std::filesystem::path dir = temp_dir();
  std::filesystem::remove_all(dir);
  std::uint64_t size_before = 0;
  {
    std::unique_ptr<SystemDisk> disk = SystemDisk::open_directory(dir.string()).value;
    storage::DurableLedger::OpenResult r = storage::DurableLedger::open(*disk);
    ASSERT_EQ(r.status, storage::StoreStatus::kOk);
    ASSERT_EQ(r.ledger->create_account({.id = 1, .currency = currency::kUSD, .allow_negative = true}), Status::kOk);
    ASSERT_EQ(r.ledger->commit(), storage::StoreStatus::kOk);
    size_before = std::filesystem::file_size(dir / storage::segment_name(1));
  }
  {
    std::ofstream out(dir / storage::segment_name(1), std::ios::binary | std::ios::app);
    out << "LWAL-torn-garbage";
  }
  std::unique_ptr<SystemDisk> disk = SystemDisk::open_directory(dir.string()).value;
  storage::DurableLedger::OpenResult r = storage::DurableLedger::open(*disk);
  ASSERT_EQ(r.status, storage::StoreStatus::kOk) << r.detail;
  EXPECT_EQ(r.info.truncated_bytes, 17u);
  EXPECT_EQ(r.ledger->last_lsn(), 1u);
  r.ledger.reset();
  disk.reset();
  EXPECT_EQ(std::filesystem::file_size(dir / storage::segment_name(1)), size_before);
  std::filesystem::remove_all(dir);
}

TEST(SystemDiskTest, NamesWithSeparatorsAreRefused) {
  const std::filesystem::path dir = temp_dir();
  std::unique_ptr<SystemDisk> disk = SystemDisk::open_directory(dir.string()).value;
  EXPECT_EQ(disk->open("../escape", OpenMode::kOpenOrCreate).status, IoStatus::kIoError);
  EXPECT_EQ(disk->open("a/b", OpenMode::kOpenOrCreate).status, IoStatus::kIoError);
  EXPECT_EQ(disk->open("..", OpenMode::kOpenOrCreate).status, IoStatus::kIoError);
  disk.reset();
  std::filesystem::remove_all(dir);
}

}  // namespace
}  // namespace ledger
