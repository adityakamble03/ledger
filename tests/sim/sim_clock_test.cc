#include "sim/sim_clock.h"

#include <gtest/gtest.h>

#include "core/invariants.h"
#include "core/ledger.h"

namespace ledger::sim {
namespace {

TEST(SimClockTest, StartsAtFixedEpochAndOnlyMovesWhenAdvanced) {
  SimClock clock;
  EXPECT_EQ(clock.monotonic_ns(), 0);
  EXPECT_EQ(clock.realtime_ns(), SimClock::kDefaultRealtimeStart);
  EXPECT_EQ(clock.realtime_ns(), clock.realtime_ns());  // reading does not move time

  clock.advance(250);
  EXPECT_EQ(clock.monotonic_ns(), 250);
  EXPECT_EQ(clock.realtime_ns(), SimClock::kDefaultRealtimeStart + 250);
}

TEST(SimClockTest, RealtimeJumpsDoNotDisturbMonotonicTime) {
  SimClock clock(/*realtime_start=*/10'000);
  clock.advance(100);
  clock.jump_realtime(-5'000);  // NTP steps the wall clock back
  EXPECT_EQ(clock.monotonic_ns(), 100);
  EXPECT_EQ(clock.realtime_ns(), 5'100);

  clock.jump_realtime(+20'000);
  EXPECT_EQ(clock.monotonic_ns(), 100);
  EXPECT_EQ(clock.realtime_ns(), 25'100);
}

TEST(SimClockDeathTest, TimeCannotRunBackwards) {
  SimClock clock;
  EXPECT_DEATH(clock.advance(-1), "LEDGER_ASSERT failed");
}

// The Clock interface in use: a ledger stamped from a simulated wall clock
// that jumps backwards keeps strictly increasing timestamps.
TEST(SimClockTest, LedgerTimestampsSurviveBackwardClockJump) {
  SimClock clock;
  Ledger ledger;
  ASSERT_EQ(ledger.create_account({.id = 1, .currency = currency::kUSD, .allow_negative = true}),
            Status::kOk);
  ASSERT_EQ(ledger.create_account({.id = 2, .currency = currency::kUSD}), Status::kOk);

  auto pay = [&](std::uint64_t k) {
    return ledger.transfer({{0, k}, 1, 2, 10, currency::kUSD}, clock.realtime_ns());
  };
  ASSERT_EQ(pay(1).status, Status::kOk);
  clock.advance(1'000);
  ASSERT_EQ(pay(2).status, Status::kOk);
  clock.jump_realtime(-3'600LL * 1'000'000'000LL);  // the wall clock steps back an hour
  clock.advance(1'000);
  ASSERT_EQ(pay(3).status, Status::kOk);

  const Timestamp t1 = ledger.find_transfer(1)->timestamp;
  const Timestamp t2 = ledger.find_transfer(2)->timestamp;
  const Timestamp t3 = ledger.find_transfer(3)->timestamp;
  EXPECT_EQ(t2, t1 + 1'000);
  EXPECT_EQ(t3, t2 + 1);  // clamped, not an hour in the past
  EXPECT_TRUE(check_invariants(ledger.state()).empty());
}

}  // namespace
}  // namespace ledger::sim
