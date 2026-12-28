#include "simulator/swarm.h"

#include <gtest/gtest.h>

#include <string>

#include "env/random.h"

namespace ledger::simulator {
namespace {

Swarm swarm_for(std::uint64_t seed, FaultMode mode) {
  Xoshiro256 rng(seed);
  return choose_swarm(rng, mode);
}

// The workload and the server settings depend only on the seed, so a mode
// changes the faults and nothing else.
void expect_same_workload(const Swarm& a, const Swarm& b) {
  EXPECT_EQ(a.clients, b.clients);
  EXPECT_EQ(a.accounts_per_client, b.accounts_per_client);
  EXPECT_EQ(a.operations_per_client, b.operations_per_client);
  EXPECT_EQ(a.max_think, b.max_think);
  EXPECT_EQ(a.fault_duration, b.fault_duration);
  EXPECT_EQ(a.server.commit_interval, b.server.commit_interval);
  EXPECT_EQ(a.server.max_batch, b.server.max_batch);
  EXPECT_EQ(a.server.checkpoint_every, b.server.checkpoint_every);
}

TEST(FaultModeTest, SwarmIsTheDefault) {
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    Xoshiro256 rng(seed);
    EXPECT_EQ(describe(choose_swarm(rng)), describe(swarm_for(seed, FaultMode::kSwarm)));
  }
}

TEST(FaultModeTest, NoneTurnsEveryFaultOff) {
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    const Swarm s = swarm_for(seed, FaultMode::kNone);
    EXPECT_EQ(s.network.drop, 0u);
    EXPECT_EQ(s.network.duplicate, 0u);
    EXPECT_LE(s.network.max_delay, 100 * kMicrosecond);
    EXPECT_EQ(s.crash_interval, 0);
    EXPECT_FALSE(s.crash_during_recovery);
    EXPECT_EQ(s.disk.write_error + s.disk.sync_error + s.disk.read_error, 0u);
    EXPECT_EQ(s.clock_jump_interval, 0);
    EXPECT_FALSE(s.bit_rot);
    expect_same_workload(s, swarm_for(seed, FaultMode::kSwarm));
  }
}

TEST(FaultModeTest, UniformTurnsEveryFaultOn) {
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    const Swarm s = swarm_for(seed, FaultMode::kUniform);
    EXPECT_GT(s.network.drop, 0u);
    EXPECT_GT(s.network.duplicate, 0u);
    EXPECT_GT(s.crash_interval, 0);
    EXPECT_TRUE(s.crash_during_recovery);
    EXPECT_GT(s.disk.write_error, 0u);
    EXPECT_GT(s.disk.sync_error, 0u);
    EXPECT_GT(s.disk.read_error, 0u);
    EXPECT_GT(s.clock_jump_interval, 0);
    EXPECT_TRUE(s.bit_rot);
    expect_same_workload(s, swarm_for(seed, FaultMode::kSwarm));
  }
}

// The segmented modes switch the uniform mode's faults on and off, so what they
// may switch on must be exactly those faults.
TEST(FaultModeTest, TheSegmentedModesHaveTheUniformFaults) {
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    const std::string uniform = describe(swarm_for(seed, FaultMode::kUniform));
    EXPECT_EQ(describe(swarm_for(seed, FaultMode::kBandit)), uniform);
    EXPECT_EQ(describe(swarm_for(seed, FaultMode::kRandomArms)), uniform);
  }
}

}  // namespace
}  // namespace ledger::simulator
