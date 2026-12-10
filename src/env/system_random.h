#pragma once

#include <cstdint>

namespace ledger {

// Production only: a 64-bit seed from the operating system's entropy source,
// for seeding Xoshiro256 outside the simulator. Never call this from code the
// simulator runs: a simulation run takes all its randomness from its seed.
std::uint64_t os_entropy_seed();

}  // namespace ledger
