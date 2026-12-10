#pragma once

#include "env/clock.h"

namespace ledger {

// Production clock backed by std::chrono::steady_clock and system_clock.
class SystemClock final : public Clock {
 public:
  Nanos monotonic_ns() const override;
  Nanos realtime_ns() const override;
};

}  // namespace ledger
