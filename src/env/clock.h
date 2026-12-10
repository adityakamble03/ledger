#pragma once

#include <cstdint>

namespace ledger {

using Nanos = std::int64_t;

// The only source of time.
//   production: SystemClock (env/system_clock.h)
//   simulation: sim::SimClock (sim/sim_clock.h), which moves only when the simulator advances it
class Clock {
 public:
  virtual ~Clock() = default;

  // Nanoseconds since an arbitrary fixed origin. Never decreases. Use for
  // timeouts and durations.
  virtual Nanos monotonic_ns() const = 0;

  // Wall-clock nanoseconds since the Unix epoch. MAY JUMP FORWARDS OR BACKWARDS
  // (NTP steps, manual changes, VM migration). Use it for timestamps only, never
  // for ordering or timeouts. The ledger clamps transfer timestamps to keep them
  // strictly increasing (DESIGN.md §4.1).
  virtual Nanos realtime_ns() const = 0;
};

}  // namespace ledger
