// Production implementation: one of the few files allowed to touch the real
// world (tools/check_determinism.py allows only src/env/system_*).
#include "env/system_clock.h"

#include <chrono>

namespace ledger {
namespace {

template <typename ClockT>
Nanos nanos_since_epoch() {
  const auto since_epoch = ClockT::now().time_since_epoch();
  return static_cast<Nanos>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count());
}

}  // namespace

Nanos SystemClock::monotonic_ns() const { return nanos_since_epoch<std::chrono::steady_clock>(); }

Nanos SystemClock::realtime_ns() const { return nanos_since_epoch<std::chrono::system_clock>(); }

}  // namespace ledger
