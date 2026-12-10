#include "sim/sim_disk.h"

#include <gtest/gtest.h>

#include <set>
#include <string>
#include <vector>

#include "env/random.h"

namespace ledger::sim {
namespace {

std::vector<std::byte> filled(std::size_t n, unsigned char value) {
  return std::vector<std::byte>(n, static_cast<std::byte>(value));
}

std::unique_ptr<File> create(SimDisk& disk, std::string_view name) {
  IoResult<std::unique_ptr<File>> r = disk.open(name, OpenMode::kCreateNew);
  EXPECT_EQ(r.status, IoStatus::kOk);
  return std::move(r.value);
}

std::vector<std::byte> contents(const SimDisk& disk, std::string_view name) {
  return disk.contents(name).value_or(std::vector<std::byte>{});
}

std::set<std::string> names(const SimDisk& disk) {
  const std::vector<std::string> list = disk.list().value;
  return {list.begin(), list.end()};
}

TEST(SimDiskTest, WritesAreVisibleBeforeSync) {
  Xoshiro256 rng(1);
  SimDisk disk(rng);
  std::unique_ptr<File> f = create(disk, "f");
  ASSERT_EQ(f->write(0, filled(10, 0xAB)), IoStatus::kOk);
  EXPECT_EQ(f->size(), 10u);
  std::vector<std::byte> out(10);
  const IoResult<std::size_t> r = f->read(0, out);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(r.value, 10u);
  EXPECT_EQ(out, filled(10, 0xAB));
  EXPECT_TRUE(disk.has_unsynced_data());
}

TEST(SimDiskTest, SyncedDataAndNamesSurvivePowerLoss) {
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    std::unique_ptr<File> f = create(disk, "f");
    ASSERT_EQ(f->write(0, filled(1500, 0x42)), IoStatus::kOk);
    ASSERT_EQ(f->sync(), IoStatus::kOk);
    ASSERT_EQ(disk.sync_namespace(), IoStatus::kOk);
    EXPECT_FALSE(disk.has_unsynced_data());
    disk.power_loss();
    EXPECT_EQ(contents(disk, "f"), filled(1500, 0x42)) << "seed " << seed;
  }
}

// The heart of the fault model: an unsynced write is lost, kept, or torn, and
// a torn write splits only at sector boundaries.
TEST(SimDiskTest, UnsyncedWriteIsLostKeptOrTornAtSectorBoundaries) {
  constexpr std::size_t kSectors = 3;
  int lost = 0, kept = 0, torn = 0;
  for (std::uint64_t seed = 1; seed <= 300; ++seed) {
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    std::unique_ptr<File> f = create(disk, "f");
    ASSERT_EQ(f->write(0, filled(kSectors * kSectorSize, 0xEE)), IoStatus::kOk);  // old data
    ASSERT_EQ(f->sync(), IoStatus::kOk);
    ASSERT_EQ(disk.sync_namespace(), IoStatus::kOk);

    std::vector<std::byte> update;
    for (std::size_t s = 0; s < kSectors; ++s) {
      const std::vector<std::byte> sector = filled(kSectorSize, static_cast<unsigned char>(s + 1));
      update.insert(update.end(), sector.begin(), sector.end());
    }
    ASSERT_EQ(f->write(0, update), IoStatus::kOk);  // never synced
    disk.power_loss();

    const std::vector<std::byte> after = contents(disk, "f");
    ASSERT_EQ(after.size(), kSectors * kSectorSize);
    std::size_t new_sectors = 0;
    for (std::size_t s = 0; s < kSectors; ++s) {
      const std::vector<std::byte> sector(after.begin() + static_cast<std::ptrdiff_t>(s * kSectorSize),
                                          after.begin() + static_cast<std::ptrdiff_t>((s + 1) * kSectorSize));
      const bool is_old = sector == filled(kSectorSize, 0xEE);
      const bool is_new = sector == filled(kSectorSize, static_cast<unsigned char>(s + 1));
      ASSERT_TRUE(is_old || is_new) << "seed " << seed << ": sector " << s << " is a mix of old and new";
      new_sectors += is_new ? 1 : 0;
    }
    if (new_sectors == 0) ++lost;
    else if (new_sectors == kSectors) ++kept;
    else ++torn;
  }
  EXPECT_GT(lost, 0);
  EXPECT_GT(kept, 0);
  EXPECT_GT(torn, 0);
}

// An unsynced append comes back as nothing, as itself, or as zeros (the length
// survived but the data did not). Never as anything else.
TEST(SimDiskTest, UnsyncedAppendIsLostKeptOrZeroFilled) {
  std::vector<std::byte> synced = filled(100, 0x11);
  std::vector<std::byte> appended = synced, zero_filled = synced;
  const std::vector<std::byte> tail = filled(100, 0x22);
  appended.insert(appended.end(), tail.begin(), tail.end());
  zero_filled.resize(200);

  int lost = 0, kept = 0, zeros = 0;
  for (std::uint64_t seed = 1; seed <= 200; ++seed) {
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    std::unique_ptr<File> f = create(disk, "f");
    ASSERT_EQ(disk.sync_namespace(), IoStatus::kOk);
    ASSERT_EQ(f->write(0, synced), IoStatus::kOk);
    ASSERT_EQ(f->sync(), IoStatus::kOk);
    ASSERT_EQ(f->write(100, filled(100, 0x22)), IoStatus::kOk);  // unsynced append
    disk.power_loss();
    const std::vector<std::byte> after = contents(disk, "f");
    if (after == synced) {
      ++lost;
    } else if (after == appended) {
      ++kept;
    } else {
      ASSERT_EQ(after, zero_filled) << "seed " << seed;
      ++zeros;
    }
  }
  EXPECT_GT(lost, 0);
  EXPECT_GT(kept, 0);
  EXPECT_GT(zeros, 0);
}

TEST(SimDiskTest, ProcessCrashKeepsThePageCacheButNotDurability) {
  int lost_after_power_loss = 0;
  for (std::uint64_t seed = 1; seed <= 100; ++seed) {
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    std::unique_ptr<File> f = create(disk, "f");
    ASSERT_EQ(disk.sync_namespace(), IoStatus::kOk);
    ASSERT_EQ(f->write(0, filled(64, 0x77)), IoStatus::kOk);  // never synced
    f.reset();

    disk.process_crash();
    EXPECT_EQ(contents(disk, "f"), filled(64, 0x77));  // still readable...
    EXPECT_TRUE(disk.has_unsynced_data());             // ...but still not durable

    disk.power_loss();
    if (contents(disk, "f") != filled(64, 0x77)) ++lost_after_power_loss;
  }
  EXPECT_GT(lost_after_power_loss, 0);
}

// After a sync_namespace(), later create/rename/remove operations survive power
// loss as a prefix: [create x, rename x->y, create z] can come back as {}, {x},
// {y} or {y, z}, but never as {x, z} or {z}.
TEST(SimDiskTest, UnsyncedNamespaceChangesSurviveAsAPrefix) {
  const std::set<std::set<std::string>> allowed = {{}, {"x"}, {"y"}, {"y", "z"}};
  std::set<std::set<std::string>> seen;
  for (std::uint64_t seed = 1; seed <= 200; ++seed) {
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    create(disk, "x");
    ASSERT_EQ(disk.rename("x", "y"), IoStatus::kOk);
    create(disk, "z");
    disk.power_loss();
    const std::set<std::string> after = names(disk);
    ASSERT_TRUE(allowed.contains(after)) << "seed " << seed;
    seen.insert(after);
  }
  EXPECT_EQ(seen, allowed);
}

TEST(SimDiskTest, RenameReplacesTargetAtomically) {
  Xoshiro256 rng(1);
  SimDisk disk(rng);
  std::unique_ptr<File> a = create(disk, "a");
  std::unique_ptr<File> b = create(disk, "b");
  ASSERT_EQ(a->write(0, filled(4, 0xAA)), IoStatus::kOk);
  ASSERT_EQ(b->write(0, filled(4, 0xBB)), IoStatus::kOk);
  ASSERT_EQ(disk.rename("a", "b"), IoStatus::kOk);
  EXPECT_EQ(names(disk), std::set<std::string>{"b"});
  EXPECT_EQ(contents(disk, "b"), filled(4, 0xAA));
  EXPECT_EQ(disk.rename("missing", "b"), IoStatus::kNotFound);
  EXPECT_EQ(disk.remove("missing"), IoStatus::kNotFound);
}

TEST(SimDiskTest, OpenModes) {
  Xoshiro256 rng(1);
  SimDisk disk(rng);
  EXPECT_EQ(disk.open("f", OpenMode::kOpenExisting).status, IoStatus::kNotFound);
  EXPECT_EQ(disk.open("f", OpenMode::kOpenOrCreate).status, IoStatus::kOk);
  EXPECT_EQ(disk.open("f", OpenMode::kCreateNew).status, IoStatus::kAlreadyExists);
  EXPECT_EQ(disk.open("f", OpenMode::kOpenExisting).status, IoStatus::kOk);
}

TEST(SimDiskTest, DieAfterFailsEverythingUntilACrash) {
  Xoshiro256 rng(1);
  SimDisk disk(rng);
  disk.die_after(2);
  std::unique_ptr<File> f = create(disk, "f");  // op 1
  ASSERT_EQ(f->write(0, filled(8, 1)), IoStatus::kOk);  // op 2
  EXPECT_EQ(f->sync(), IoStatus::kIoError);  // op 3: the machine is gone
  EXPECT_TRUE(disk.dead());
  std::vector<std::byte> out(8);
  EXPECT_EQ(f->read(0, out).status, IoStatus::kIoError);
  EXPECT_EQ(disk.open("g", OpenMode::kOpenOrCreate).status, IoStatus::kIoError);
  EXPECT_EQ(disk.list().status, IoStatus::kIoError);  // never "empty": that would look like a fresh disk
  EXPECT_EQ(disk.mutating_ops(), 2u);
  f.reset();

  disk.power_loss();
  EXPECT_FALSE(disk.dead());
  EXPECT_EQ(disk.open("g", OpenMode::kOpenOrCreate).status, IoStatus::kOk);  // and stays alive
  EXPECT_EQ(disk.sync_namespace(), IoStatus::kOk);
}

TEST(SimDiskTest, FailedSyncMayDropDirtyData) {
  int reverted = 0, kept_dirty = 0;
  for (std::uint64_t seed = 1; seed <= 100; ++seed) {
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    std::unique_ptr<File> f = create(disk, "f");
    ASSERT_EQ(f->write(0, filled(16, 0x01)), IoStatus::kOk);
    ASSERT_EQ(f->sync(), IoStatus::kOk);
    disk.set_faults({.sync_error = SimDisk::Faults::kDenominator});  // every sync fails
    ASSERT_EQ(f->write(0, filled(16, 0x02)), IoStatus::kOk);
    EXPECT_EQ(f->sync(), IoStatus::kIoError);
    (contents(disk, "f") == filled(16, 0x01) ? reverted : kept_dirty) += 1;
  }
  EXPECT_GT(reverted, 0);    // the write silently vanished (fsyncgate)
  EXPECT_GT(kept_dirty, 0);  // or is still dirty, not durable
}

TEST(SimDiskTest, BitRotIsPersistent) {
  Xoshiro256 rng(1);
  SimDisk disk(rng);
  std::unique_ptr<File> f = create(disk, "f");
  ASSERT_EQ(f->write(0, filled(8, 0x00)), IoStatus::kOk);
  ASSERT_EQ(f->sync(), IoStatus::kOk);
  ASSERT_EQ(disk.sync_namespace(), IoStatus::kOk);
  f.reset();
  disk.flip_bit("f", 3, 5);
  std::vector<std::byte> expected = filled(8, 0x00);
  expected[3] = static_cast<std::byte>(1 << 5);
  EXPECT_EQ(contents(disk, "f"), expected);
  disk.power_loss();
  EXPECT_EQ(contents(disk, "f"), expected);
}

// Same seed, same crash outcome: the property that makes failures replayable.
TEST(SimDiskTest, SameSeedSameOutcome) {
  auto run = [](std::uint64_t seed) {
    Xoshiro256 rng(seed);
    SimDisk disk(rng);
    std::unique_ptr<File> f = create(disk, "f");
    for (std::size_t i = 0; i < 8; ++i) {
      EXPECT_EQ(f->write(i * 700, filled(700, static_cast<unsigned char>(i))), IoStatus::kOk);
    }
    f.reset();
    create(disk, "g");
    disk.power_loss();
    return std::make_pair(names(disk), contents(disk, "f"));
  };
  std::set<std::pair<std::set<std::string>, std::vector<std::byte>>> outcomes;
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    EXPECT_EQ(run(seed), run(seed)) << "seed " << seed;
    outcomes.insert(run(seed));
  }
  EXPECT_GT(outcomes.size(), 1u);  // and different seeds really do differ
}

TEST(SimDiskDeathTest, UsingAHandleAfterACrashIsATestBug) {
  EXPECT_DEATH(
      {
        Xoshiro256 rng(1);
        SimDisk disk(rng);
        std::unique_ptr<File> f = create(disk, "f");
        disk.process_crash();
        (void)f->size();
      },
      "handle used after a crash");
}

}  // namespace
}  // namespace ledger::sim
