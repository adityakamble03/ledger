#pragma once

#include <limits>

#include "common/assert.h"
#include "env/clock.h"

namespace ledger::sim {

// A simulated clock. Time moves only when the simulator calls advance().
//
//   realtime = monotonic + offset
//
// jump_realtime() changes the offset, which models an NTP step or an operator
// changing the clock: wall-clock time jumps while monotonic time is unaffected,
// as on a real machine.
class SimClock final : public Clock {
 public:
  // 2026-01-01T00:00:00Z. Arbitrary, but fixed so runs are reproducible.
  static constexpr Nanos kDefaultRealtimeStart = 1'767'225'600LL * 1'000'000'000LL;

  explicit SimClock(Nanos realtime_start = kDefaultRealtimeStart) : offset_(realtime_start) {}

  Nanos monotonic_ns() const override { return monotonic_; }
  Nanos realtime_ns() const override { return monotonic_ + offset_; }

  // Time passes. Both clocks move forward by `delta` (>= 0).
  void advance(Nanos delta) {
    LEDGER_ASSERT(delta >= 0);
    LEDGER_ASSERT(monotonic_ <= std::numeric_limits<Nanos>::max() - delta);
    monotonic_ += delta;
  }

  // Fault: the wall clock steps by `delta`, which may be negative.
  void jump_realtime(Nanos delta) { offset_ += delta; }

 private:
  Nanos monotonic_ = 0;
  Nanos offset_;
};

}  // namespace ledger::sim
