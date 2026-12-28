#include "simulator/swarm.h"

#include <algorithm>
#include <cstddef>

namespace ledger::simulator {
namespace {

template <typename T, std::size_t N>
T pick(Random& rng, const T (&options)[N]) {
  return options[static_cast<std::size_t>(rng.uniform(N))];
}

std::string duration(Nanos t) {
  if (t == 0) return "0";
  if (t % kSecond == 0) return std::to_string(t / kSecond) + "s";
  if (t % kMillisecond == 0) return std::to_string(t / kMillisecond) + "ms";
  return std::to_string(t / kMicrosecond) + "us";
}

// Out of 1'000'000, as a percentage with up to two decimals: 10'000 -> "1%".
std::string percent(std::uint64_t per_million) {
  const std::uint64_t hundredths = per_million / 100;
  std::string s = std::to_string(hundredths / 100);
  if (hundredths % 100 != 0) {
    const std::uint64_t frac = hundredths % 100;
    s += frac < 10 ? ".0" + std::to_string(frac) : "." + std::to_string(frac);
  }
  return s + "%";
}

}  // namespace

namespace {

// A timeout shorter than a round trip would make every request a retry.
void set_client_timeouts(Swarm& s) {
  s.client_initial_timeout = 2 * s.network.max_delay + s.server.commit_interval + 5 * kMillisecond;
  s.client_max_timeout = std::max(kSecond, 4 * s.client_initial_timeout);
}

}  // namespace

const char* to_string(FaultMode mode) {
  switch (mode) {
    case FaultMode::kSwarm: return "swarm";
    case FaultMode::kUniform: return "uniform";
    case FaultMode::kNone: return "none";
    case FaultMode::kRandomArms: return "random-arms";
    case FaultMode::kBandit: return "bandit";
  }
  return "<unknown FaultMode>";
}

Swarm choose_swarm(Random& rng, FaultMode mode) {
  Swarm s;
  s.clients = static_cast<std::uint32_t>(2 + rng.uniform(7));              // 2..8
  s.accounts_per_client = static_cast<std::uint32_t>(2 + rng.uniform(3));  // 2..4
  s.operations_per_client = 20 + rng.uniform(131);                         // 20..150
  s.max_think = pick(rng, {Nanos{0}, kMillisecond, 10 * kMillisecond});

  s.network.drop = pick(rng, {std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{10'000},
                              std::uint64_t{50'000}, std::uint64_t{200'000}});
  s.network.duplicate =
      pick(rng, {std::uint64_t{0}, std::uint64_t{0}, std::uint64_t{10'000}, std::uint64_t{100'000}});
  s.network.min_delay = 10 * kMicrosecond;
  s.network.max_delay = pick(rng, {100 * kMicrosecond, 2 * kMillisecond, 20 * kMillisecond,
                                   300 * kMillisecond});

  if (rng.chance(2, 3)) s.crash_interval = pick(rng, {20 * kMillisecond, 200 * kMillisecond, 2 * kSecond});
  s.crash_during_recovery = s.crash_interval > 0 && rng.chance(1, 2);
  if (rng.chance(1, 4)) {
    s.disk.write_error = pick(rng, {std::uint64_t{1'000}, std::uint64_t{10'000}});
    s.disk.sync_error = pick(rng, {std::uint64_t{1'000}, std::uint64_t{10'000}});
    s.disk.read_error = pick(rng, {std::uint64_t{0}, std::uint64_t{1'000}});
  }
  if (rng.chance(1, 2)) {
    s.clock_jump_interval = pick(rng, {10 * kMillisecond, kSecond});
    s.clock_jump_max = pick(rng, {kMillisecond, 3600 * kSecond});
  }
  s.bit_rot = rng.chance(1, 8);
  s.fault_duration = pick(rng, {kSecond, 5 * kSecond, 30 * kSecond});

  s.server.commit_interval = pick(rng, {Nanos{0}, kMillisecond, 5 * kMillisecond});
  s.server.max_batch = pick(rng, {std::size_t{1}, std::size_t{8}, std::size_t{64}});
  s.server.checkpoint_every = pick(rng, {std::uint64_t{0}, std::uint64_t{10}, std::uint64_t{100}});

  // Everything above is drawn in every mode, so the workload and the server
  // settings depend only on the seed. The modes differ only in the faults.
  if (mode == FaultMode::kNone) {
    s.network.drop = 0;
    s.network.duplicate = 0;
    s.network.max_delay = 100 * kMicrosecond;  // the swarm's smallest choice
    s.crash_interval = 0;
    s.crash_during_recovery = false;
    s.disk = {};
    s.clock_jump_interval = 0;
    s.clock_jump_max = 0;
    s.bit_rot = false;
  } else if (mode == FaultMode::kUniform || is_segmented(mode)) {
    // Every fault on. A fault the swarm left off gets one of its nonzero rates.
    if (s.network.drop == 0) {
      s.network.drop = pick(rng, {std::uint64_t{10'000}, std::uint64_t{50'000}, std::uint64_t{200'000}});
    }
    if (s.network.duplicate == 0) s.network.duplicate = pick(rng, {std::uint64_t{10'000}, std::uint64_t{100'000}});
    if (s.crash_interval == 0) s.crash_interval = pick(rng, {20 * kMillisecond, 200 * kMillisecond, 2 * kSecond});
    s.crash_during_recovery = true;
    if (s.disk.write_error == 0) {
      s.disk.write_error = pick(rng, {std::uint64_t{1'000}, std::uint64_t{10'000}});
      s.disk.sync_error = pick(rng, {std::uint64_t{1'000}, std::uint64_t{10'000}});
    }
    s.disk.read_error = 1'000;
    if (s.clock_jump_interval == 0) {
      s.clock_jump_interval = pick(rng, {10 * kMillisecond, kSecond});
      s.clock_jump_max = pick(rng, {kMillisecond, 3600 * kSecond});
    }
    s.bit_rot = true;
  }
  set_client_timeouts(s);
  return s;
}

std::string describe(const Swarm& s) {
  std::string d = "clients=" + std::to_string(s.clients) + " ops/client=" +
                  std::to_string(s.operations_per_client) + " accounts/client=" +
                  std::to_string(s.accounts_per_client) + " think<=" + duration(s.max_think);
  d += " | net: drop=" + percent(s.network.drop) + " dup=" + percent(s.network.duplicate) +
       " delay=" + duration(s.network.min_delay) + ".." + duration(s.network.max_delay);
  d += " | crashes=" + (s.crash_interval > 0 ? "every~" + duration(s.crash_interval) : std::string("off"));
  if (s.crash_during_recovery) d += "+during-recovery";
  if (s.disk.write_error + s.disk.sync_error + s.disk.read_error > 0) {
    d += " | disk errors: write=" + percent(s.disk.write_error) + " sync=" + percent(s.disk.sync_error) +
         " read=" + percent(s.disk.read_error);
  }
  if (s.clock_jump_interval > 0) {
    d += " | clock jumps every~" + duration(s.clock_jump_interval) + " up to " + duration(s.clock_jump_max);
  }
  if (s.bit_rot) d += " | bit rot";
  d += " | heal at " + duration(s.fault_duration);
  d += " | server: commit<=" + duration(s.server.commit_interval) + " batch<=" +
       std::to_string(s.server.max_batch) + " checkpoint=" +
       (s.server.checkpoint_every > 0 ? "every " + std::to_string(s.server.checkpoint_every) : std::string("off"));
  return d;
}

}  // namespace ledger::simulator
