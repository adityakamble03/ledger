#include "simulator/arm_scheduler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <set>
#include <vector>

namespace ledger::simulator {
namespace {

TEST(FixedPointTest, Log2MatchesKnownValues) {
  EXPECT_EQ(log2_q16(1), 0u);
  EXPECT_EQ(log2_q16(2), 65'536u);
  EXPECT_EQ(log2_q16(3), 103'872u);   // log2(3) = 1.584962...
  EXPECT_EQ(log2_q16(10), 217'705u);  // log2(10) = 3.321928...
  for (unsigned k = 0; k < 64; ++k) EXPECT_EQ(log2_q16(std::uint64_t{1} << k), std::uint64_t{k} << 16);
  std::uint64_t previous = 0;
  for (std::uint64_t n = 1; n < 5'000; ++n) {
    EXPECT_GE(log2_q16(n), previous);
    previous = log2_q16(n);
  }
}

TEST(FixedPointTest, SquareRootIsTheFloor) {
  for (std::uint64_t n = 0; n < 5'000; ++n) {
    const std::uint64_t root = integer_sqrt(n);
    EXPECT_LE(root * root, n);
    EXPECT_GT((root + 1) * (root + 1), n);
  }
  EXPECT_EQ(integer_sqrt(UINT64_MAX), 4'294'967'295u);
}

TEST(FixedPointTest, Ucb1IndexMatchesTheFormula) {
  // 0.5 + sqrt(2 ln(100) / 10) = 1.459705..., times 2^16 = 95'663.2
  EXPECT_NEAR(static_cast<double>(ucb1_index_q16(5, 10, 100)), 95'663.2, 4.0);
  // 0 + sqrt(2 ln(1000) / 1000) = 0.117541..., times 2^16 = 7'703.2
  EXPECT_NEAR(static_cast<double>(ucb1_index_q16(0, 1000, 1000)), 7'703.2, 4.0);
}

TEST(UcbSchedulerTest, TriesEveryArmOnceFirstInASeededOrder) {
  auto first_round = [](std::uint64_t seed) {
    UcbScheduler s(seed);
    std::vector<Arm> order;
    for (std::size_t i = 0; i < kArmCount; ++i) {
      order.push_back(s.next());
      s.observe(order.back(), Signature{});
    }
    return order;
  };
  const std::vector<Arm> order = first_round(1);
  EXPECT_EQ(std::set<Arm>(order.begin(), order.end()).size(), kArmCount);
  EXPECT_EQ(first_round(1), order);
  EXPECT_NE(first_round(2), order);
}

TEST(UcbSchedulerTest, RewardsOnlySignaturesNotSeenBefore) {
  UcbScheduler s(1);
  s.observe(3, Signature{.recovery_path = 1, .wal_bucket = 2, .statuses = 4});
  s.observe(3, Signature{.recovery_path = 1, .wal_bucket = 2, .statuses = 4});
  s.observe(5, Signature{.recovery_path = 1, .wal_bucket = 2, .statuses = 4});  // new for the arm, not for the campaign
  s.observe(5, Signature{.recovery_path = 1, .wal_bucket = 3, .statuses = 4});
  EXPECT_EQ(s.arms()[3].pulls, 2u);
  EXPECT_EQ(s.arms()[3].rewards, 1u);
  EXPECT_EQ(s.arms()[5].pulls, 2u);
  EXPECT_EQ(s.arms()[5].rewards, 1u);
}

TEST(UcbSchedulerTest, PrefersTheArmThatKeepsFindingNewBehaviour) {
  UcbScheduler s(7);
  constexpr Arm kGood = 6;
  std::uint32_t fresh = 1;
  for (int i = 0; i < 2'000; ++i) {
    const Arm arm = s.next();
    s.observe(arm, arm == kGood ? Signature{.statuses = ++fresh} : Signature{});
  }
  // Every other arm is still tried now and then, and none is starved.
  EXPECT_GT(s.arms()[kGood].pulls, 1'000u);
  for (const UcbScheduler::ArmStats& arm : s.arms()) EXPECT_GE(arm.pulls, 5u);
}

TEST(RandomArmSchedulerTest, DrawsEveryArmAboutEquallyOften) {
  RandomArmScheduler s(1);
  std::array<int, kArmCount> count{};
  for (int i = 0; i < 16'000; ++i) ++count[s.next()];
  for (const int c : count) EXPECT_NEAR(c, 1'000, 150);
}

TEST(FixedArmsTest, EncodingRoundTripsAndRejectsJunk) {
  std::vector<Arm> arms;
  for (std::size_t i = 0; i < kArmCount; ++i) arms.push_back(static_cast<Arm>(i));
  EXPECT_EQ(encode_arms(arms), "0123456789abcdef");
  EXPECT_EQ(decode_arms("0123456789abcdef"), arms);
  EXPECT_EQ(decode_arms(""), std::nullopt);
  EXPECT_EQ(decode_arms("0g"), std::nullopt);
  EXPECT_EQ(decode_arms("F"), std::nullopt);

  FixedArms s({3, 0});
  EXPECT_EQ(s.next(), 3);
  EXPECT_EQ(s.next(), 0);
  EXPECT_EQ(s.next(), kAllFaults);
}

TEST(FixedArmsTest, ArmsAreNamed) {
  EXPECT_EQ(describe_arm(0), "none");
  EXPECT_EQ(describe_arm(kArmCrashes | kArmDisk), "crashes+disk");
  EXPECT_EQ(describe_arm(kAllFaults), "network+crashes+disk+clock");
}

}  // namespace
}  // namespace ledger::simulator
