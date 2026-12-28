#pragma once

#include <cstdint>
#include <string>

#include "env/clock.h"
#include "env/random.h"
#include "server/server.h"
#include "sim/sim_disk.h"
#include "sim/sim_network.h"

namespace ledger::simulator {

inline constexpr Nanos kMicrosecond = 1'000;
inline constexpr Nanos kMillisecond = 1'000'000;
inline constexpr Nanos kSecond = 1'000'000'000;

// Everything a run's seed chooses about the run besides the order of events:
// workload size, which faults are enabled and how often they strike, and the
// server's tuning. Swarm testing (Groce et al., ISSTA 2012; DESIGN.md §8):
// varying the mix per seed reaches states that one uniform mix of every fault
// rarely does. For example, a server that crashes every 20 ms never builds a
// long log, and one that never crashes never recovers.
struct Swarm {
  // Workload
  std::uint32_t clients = 2;
  std::uint32_t accounts_per_client = 2;      // ordinary accounts, besides two funding accounts
  std::uint64_t operations_per_client = 0;    // after account setup
  Nanos max_think = 0;                        // pause between a client's operations
  Nanos client_initial_timeout = 0;           // first retry timeout; doubles up to the max
  Nanos client_max_timeout = 0;

  // Faults, all active until `fault_duration`, then healed (for L1)
  sim::SimNetwork::Faults network{};
  sim::SimDisk::Faults disk{};
  Nanos crash_interval = 0;                   // mean time between server crashes; 0 = none
  bool crash_during_recovery = false;         // sometimes crash again while recovering
  Nanos clock_jump_interval = 0;              // mean time between wall-clock jumps; 0 = none
  Nanos clock_jump_max = 0;                   // largest jump, either direction
  bool bit_rot = false;                       // one bit flip in synced data, once
  Nanos fault_duration = 0;

  server::ServerConfig server{};
};

// Which faults a run injects. The workload and server settings are drawn the
// same way in every mode, so one seed gives the same workload in each.
enum class FaultMode : std::uint8_t {
  kSwarm,    // each seed chooses which faults are on, and how often (the default)
  kUniform,  // every fault on in every seed, at rates drawn from the swarm's nonzero choices
  kNone,     // no faults: no crashes, disk errors, clock jumps or bit rot; a perfect,
             // fast network (the final power loss that checks D1 still happens)
  // Uniform's faults, but switched on and off in segments within a run (DESIGN.md §10):
  kRandomArms,  // which classes are on is drawn at random for each segment
  kBandit,      // a UCB1 bandit chooses, rewarded for new behaviour
};

// True for the modes that switch faults in segments.
constexpr bool is_segmented(FaultMode mode) {
  return mode == FaultMode::kRandomArms || mode == FaultMode::kBandit;
}

Swarm choose_swarm(Random& rng, FaultMode mode = FaultMode::kSwarm);
const char* to_string(FaultMode mode);
std::string describe(const Swarm& swarm);

}  // namespace ledger::simulator
