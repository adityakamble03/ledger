// Production implementation: one of the few files allowed to touch the real
// world (tools/check_determinism.py allows only src/env/system_*).
#include "env/system_random.h"

#include <random>

namespace ledger {

std::uint64_t os_entropy_seed() {
  std::random_device device;
  // random_device yields 32-bit values; take two.
  const auto hi = static_cast<std::uint64_t>(device());
  const auto lo = static_cast<std::uint64_t>(device());
  return (hi << 32) | (lo & 0xFFFFFFFFULL);
}

}  // namespace ledger
