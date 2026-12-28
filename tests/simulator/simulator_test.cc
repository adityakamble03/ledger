// End-to-end simulation runs (DESIGN.md §8).
//
// Replay one seed:  LEDGER_SEED=<seed> ledger_tests --gtest_filter='SimulatorTest.*'
// or, with the full event trace:  ledger_sim --seed=<seed> --trace
#include "simulator/simulator.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "common/planted_bugs.h"
#include "simulator/arm_scheduler.h"

namespace ledger::simulator {
namespace {

TEST(SimulatorTest, SameSeedSameRun) {
  const RunResult a = run_simulation(42);
  const RunResult b = run_simulation(42);
  EXPECT_EQ(a.digest, b.digest);
  EXPECT_EQ(a.stats.events, b.stats.events);
  EXPECT_EQ(a.stats.sim_time, b.stats.sim_time);
  EXPECT_NE(a.digest, run_simulation(43).digest);
}

// A failure's replay command must name everything that decides the run, or
// replaying it would pass. Seed 1 fails with B1 in both modes (time_to_find).
TEST(SimulatorTest, TheReplayCommandNamesTheFaultModeAndThePlantedBug) {
  if (!planted::kCompiledIn) GTEST_SKIP() << "built with LEDGER_PLANTED_BUGS=OFF";
  const planted::ScopedBug bug(planted::Bug::kAckBeforeSync);
  const RunResult swarm = run_simulation(1);
  ASSERT_FALSE(swarm.passed());
  EXPECT_NE(swarm.report.find("replay: ledger_sim --seed=1 --bug=1 --trace\n"), std::string::npos) << swarm.report;
  const RunResult uniform = run_simulation(1, RunOptions{.faults = FaultMode::kUniform});
  ASSERT_FALSE(uniform.passed());
  EXPECT_NE(uniform.report.find("replay: ledger_sim --seed=1 --faults=uniform --bug=1 --trace\n"), std::string::npos)
      << uniform.report;

  // The bandit's run is replayed from its arms: the same failure at the same event.
  const RunResult bandit = run_simulation(1, RunOptions{.faults = FaultMode::kBandit});
  ASSERT_FALSE(bandit.passed());
  const std::string arms = encode_arms(bandit.arms);
  EXPECT_NE(bandit.report.find("replay: ledger_sim --seed=1 --faults=bandit --arms=" + arms + " --bug=1 --trace\n"),
            std::string::npos)
      << bandit.report;
  FixedArms recorded(decode_arms(arms).value());
  const RunResult replay = run_simulation(1, RunOptions{.faults = FaultMode::kBandit, .scheduler = &recorded});
  EXPECT_EQ(replay.digest, bandit.digest);
  EXPECT_FALSE(replay.passed());
}

// The baselines that bench/time_to_find.py compares against must not report
// failures of their own when no bug is planted.
TEST(SimulatorTest, TheNoFaultAndUniformModesPassToo) {
  for (const FaultMode mode : {FaultMode::kNone, FaultMode::kUniform}) {
    for (std::uint64_t seed = 1; seed <= 30; ++seed) {
      const RunResult r = run_simulation(seed, RunOptions{.faults = mode});
      EXPECT_TRUE(r.passed()) << to_string(mode) << " faults:\n" << r.report;
    }
  }
}

TEST(SimulatorTest, TheSegmentedModesPassAndSwitchTheirFaults) {
  for (const FaultMode mode : {FaultMode::kRandomArms, FaultMode::kBandit}) {
    const std::unique_ptr<ArmScheduler> scheduler = make_scheduler(mode, 1);
    std::set<Arm> used;
    RunStats total;
    for (std::uint64_t seed = 1; seed <= 30; ++seed) {
      const RunResult r = run_simulation(seed, RunOptions{.faults = mode, .scheduler = scheduler.get()});
      EXPECT_TRUE(r.passed()) << to_string(mode) << " faults:\n" << r.report;
      ASSERT_FALSE(r.arms.empty());
      used.insert(r.arms.begin(), r.arms.end());
      total.crashes += r.stats.crashes;
      total.messages_dropped += r.stats.messages_dropped;
      total.clock_jumps += r.stats.clock_jumps;
      total.disk_error_exits += r.stats.disk_error_exits;
    }
    EXPECT_EQ(used.size(), kArmCount) << to_string(mode);
    EXPECT_GT(total.crashes, 0u);
    EXPECT_GT(total.messages_dropped, 0u);
    EXPECT_GT(total.clock_jumps, 0u);
    EXPECT_GT(total.disk_error_exits, 0u);
  }
}

// A bandit's run depends on the runs before it, so what must repeat is the
// whole campaign. One run of it is replayed alone from its seed and its arms.
TEST(SimulatorTest, ABanditCampaignRepeatsAndEachRunReplaysFromItsArms) {
  auto campaign = [] {
    const std::unique_ptr<ArmScheduler> scheduler = make_scheduler(FaultMode::kBandit, 1);
    std::vector<RunResult> runs;
    for (std::uint64_t seed = 1; seed <= 10; ++seed) {
      runs.push_back(run_simulation(seed, RunOptions{.faults = FaultMode::kBandit, .scheduler = scheduler.get()}));
    }
    return runs;
  };
  const std::vector<RunResult> first = campaign();
  const std::vector<RunResult> second = campaign();
  for (std::size_t i = 0; i < first.size(); ++i) {
    EXPECT_EQ(first[i].digest, second[i].digest);
    EXPECT_EQ(first[i].arms, second[i].arms);
    FixedArms recorded(first[i].arms);
    const RunResult replay =
        run_simulation(first[i].seed, RunOptions{.faults = FaultMode::kBandit, .scheduler = &recorded});
    EXPECT_EQ(replay.digest, first[i].digest) << "seed " << first[i].seed;
  }
  // What the bandit learned earlier in the campaign matters to a later run.
  EXPECT_NE(first[5].arms, run_simulation(6, RunOptions{.faults = FaultMode::kBandit}).arms);
}

// The arm with every class on is the uniform mode, and the arm with none on
// never crashes the server, except for the final power loss.
TEST(SimulatorTest, TheArmsSwitchExactlyTheUniformFaults) {
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    FixedArms all({});  // no recorded arms: every segment gets kAllFaults
    const RunResult on = run_simulation(seed, RunOptions{.faults = FaultMode::kBandit, .scheduler = &all});
    const RunResult uniform = run_simulation(seed, RunOptions{.faults = FaultMode::kUniform});
    EXPECT_EQ(on.stats.events, uniform.stats.events);
    EXPECT_EQ(on.stats.sim_time, uniform.stats.sim_time);
    EXPECT_EQ(on.stats.crashes, uniform.stats.crashes);
    EXPECT_EQ(on.stats.messages_dropped, uniform.stats.messages_dropped);

    FixedArms none(std::vector<Arm>(100'000, 0));
    const RunResult off = run_simulation(seed, RunOptions{.faults = FaultMode::kBandit, .scheduler = &none});
    EXPECT_TRUE(off.passed()) << off.report;
    EXPECT_EQ(off.stats.crashes, off.stats.stopped_on_corruption ? 0u : 1u);
    EXPECT_EQ(off.stats.messages_dropped + off.stats.messages_duplicated, 0u);
    EXPECT_EQ(off.stats.clock_jumps, 0u);
    EXPECT_EQ(off.stats.disk_error_exits, 0u);
  }
}

// Runs many seeds. Every run must pass, and across them the runs must reach
// every situation the simulator claims to test: a fault that never fires, or
// a recovery path never taken, would make "all seeds pass" meaningless.
TEST(SimulatorTest, ManySeedsPassAndReachEveryFaultAndOutcome) {
  std::vector<std::uint64_t> seeds;
  if (const char* env = std::getenv("LEDGER_SEED")) {
    seeds.push_back(std::strtoull(env, nullptr, 10));
  } else {
    for (std::uint64_t s = 1; s <= 120; ++s) seeds.push_back(s);
  }

  RunStats total;
  std::uint64_t healed_runs = 0;
  for (std::uint64_t seed : seeds) {
    const RunResult r = run_simulation(seed);
    ASSERT_TRUE(r.passed()) << r.report;
    const RunStats& s = r.stats;
    total.operations += s.operations;
    total.retries += s.retries;
    total.messages_dropped += s.messages_dropped;
    total.messages_duplicated += s.messages_duplicated;
    total.messages_discarded += s.messages_discarded;
    total.replayed_replies += s.replayed_replies;
    total.crashes += s.crashes;
    total.crashes_mid_operation += s.crashes_mid_operation;
    total.power_losses += s.power_losses;
    total.disk_error_exits += s.disk_error_exits;
    total.restarts += s.restarts;
    total.failed_restarts += s.failed_restarts;
    total.torn_tails += s.torn_tails;
    total.snapshot_recoveries += s.snapshot_recoveries;
    total.checkpoints += s.checkpoints;
    total.clock_jumps += s.clock_jumps;
    total.bit_flips += s.bit_flips;
    total.stopped_on_corruption = total.stopped_on_corruption || s.stopped_on_corruption;
    total.checks.effects_verified += s.checks.effects_verified;
    total.checks.recoveries_checked += s.checks.recoveries_checked;
    for (std::size_t i = 0; i < s.replies_by_status.size(); ++i) total.replies_by_status[i] += s.replies_by_status[i];
    if (s.healed && !s.stopped_on_corruption) ++healed_runs;
  }

  std::printf("[ sim     ] %zu seeds: %llu operations, %llu retries, %llu crashes (%llu mid-operation, %llu power "
              "losses), %llu recoveries, %llu failed recoveries, %llu torn tails, %llu from snapshot, %llu disk-error "
              "exits, %llu clock jumps, %llu bit flips, %llu acknowledged effects verified after recovery\n",
              seeds.size(), static_cast<unsigned long long>(total.operations),
              static_cast<unsigned long long>(total.retries), static_cast<unsigned long long>(total.crashes),
              static_cast<unsigned long long>(total.crashes_mid_operation),
              static_cast<unsigned long long>(total.power_losses), static_cast<unsigned long long>(total.restarts),
              static_cast<unsigned long long>(total.failed_restarts), static_cast<unsigned long long>(total.torn_tails),
              static_cast<unsigned long long>(total.snapshot_recoveries),
              static_cast<unsigned long long>(total.disk_error_exits),
              static_cast<unsigned long long>(total.clock_jumps), static_cast<unsigned long long>(total.bit_flips),
              static_cast<unsigned long long>(total.checks.effects_verified));

  if (seeds.size() == 1) return;
  EXPECT_GT(total.retries, 0u);
  EXPECT_GT(total.messages_dropped, 0u);
  EXPECT_GT(total.messages_duplicated, 0u);
  EXPECT_GT(total.messages_discarded, 0u);
  EXPECT_GT(total.replayed_replies, 0u);
  EXPECT_GT(total.crashes_mid_operation, 0u);
  EXPECT_GT(total.power_losses, 0u);
  EXPECT_GT(total.disk_error_exits, 0u);
  EXPECT_GT(total.restarts, 0u);
  EXPECT_GT(total.failed_restarts, 0u);
  EXPECT_GT(total.torn_tails, 0u);
  EXPECT_GT(total.snapshot_recoveries, 0u);
  EXPECT_GT(total.clock_jumps, 0u);
  EXPECT_GT(total.bit_flips, 0u);
  EXPECT_TRUE(total.stopped_on_corruption);
  EXPECT_GT(healed_runs, 0u);
  EXPECT_GT(total.checks.effects_verified, 0u);
  for (std::size_t i = 0; i < total.replies_by_status.size(); ++i) {
    EXPECT_GT(total.replies_by_status[i], 0u) << "no reply ever had status " << to_string(static_cast<Status>(i));
  }
}

}  // namespace
}  // namespace ledger::simulator
