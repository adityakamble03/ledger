#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <string>
#include <vector>

#include "env/clock.h"
#include "simulator/arm_scheduler.h"
#include "simulator/checker.h"
#include "simulator/swarm.h"

namespace ledger::simulator {

struct RunOptions {
  bool echo_trace = false;     // print every event as it happens
  std::size_t trace_tail = 80;  // events shown in a failure report
  FaultMode faults = FaultMode::kSwarm;
  // Segmented modes only: who picks each segment's faults. Not owned. It keeps
  // what it learned when several runs share it. If null, the run gets a new
  // one from make_scheduler(faults, seed).
  ArmScheduler* scheduler = nullptr;
};

// Counters for one run: what actually happened, so tests can assert that the
// runs reach the situations they claim to test.
struct RunStats {
  std::uint64_t events = 0;  // until the run ended or failed
  Nanos sim_time = 0;
  std::uint64_t operations = 0;  // completed by clients
  std::uint64_t retries = 0;
  std::uint64_t stale_replies = 0;
  std::uint64_t messages_sent = 0;
  std::uint64_t messages_dropped = 0;
  std::uint64_t messages_duplicated = 0;
  std::uint64_t messages_discarded = 0;  // arrived while the server was down
  std::uint64_t replayed_replies = 0;
  std::array<std::uint64_t, 13> replies_by_status{};  // indexed by Status
  std::uint64_t crashes = 0;                           // server crashes, all causes
  std::uint64_t crashes_mid_operation = 0;             // the disk died during a server write or sync
  std::uint64_t power_losses = 0;
  std::uint64_t disk_error_exits = 0;  // the server stopped on an I/O error
  std::uint64_t restarts = 0;          // successful recoveries after a crash
  std::uint64_t failed_restarts = 0;   // recovery itself failed (crash or I/O error during it)
  std::uint64_t torn_tails = 0;        // recoveries that truncated a torn WAL tail
  std::uint64_t snapshot_recoveries = 0;
  std::uint64_t commits = 0;
  std::uint64_t checkpoints = 0;
  std::uint64_t clock_jumps = 0;
  std::uint64_t bit_flips = 0;
  bool healed = false;                 // the run reached the fault-free phase
  bool stopped_on_corruption = false;  // recovery detected injected corruption and refused to start (D3)
  Checker::Stats checks{};
};

struct RunResult {
  std::uint64_t seed = 0;
  Swarm swarm{};
  std::optional<Failure> failure;
  std::vector<Arm> arms;     // segmented modes: the arm of each segment
  std::string report;       // on failure: what, when, the swarm, the last events, how to replay
  std::uint64_t digest = 0;  // of the whole event trace: equal seeds give equal digests
  RunStats stats{};

  bool passed() const { return !failure.has_value(); }
};

// The scheduler of a campaign that starts at `first_seed`, with a random stream
// of its own. Requires is_segmented(mode).
std::unique_ptr<ArmScheduler> make_scheduler(FaultMode mode, std::uint64_t first_seed);

// Runs one deterministic simulation: K clients and one ledger server over a
// SimNetwork, a SimDisk and a SimClock, all driven by `seed`. DESIGN.md §8.
//
// Faults (as chosen by the seed's swarm) are active until the swarm's
// fault_duration, then stop. Every client must then finish (L1). The run ends
// when every client is done: the server then loses power once more and every
// acknowledged effect must survive (D1).
//
// In a segmented mode the run also depends on the scheduler it is given, and so
// on the earlier runs that scheduler saw. RunResult::arms records its choices;
// the same seed with FixedArms(arms) is the same run.
RunResult run_simulation(std::uint64_t seed, const RunOptions& options = {});

}  // namespace ledger::simulator
