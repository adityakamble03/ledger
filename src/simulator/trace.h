#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>

#include "env/clock.h"

namespace ledger::simulator {

// The event log of one simulation run.
//
// Every line is folded into a 64-bit FNV-1a digest, so two runs of the same
// seed can be compared exactly (the determinism test does). Only the last
// `keep` lines are kept, for failure reports; `echo` prints every line as it
// happens (ledger_sim --trace).
class Trace {
 public:
  Trace(const Clock& clock, bool echo, std::size_t keep) : clock_(clock), echo_(echo), keep_(keep) {}

  void add(const std::string& event);

  std::uint64_t digest() const { return digest_; }
  std::uint64_t lines() const { return lines_; }
  std::string tail() const;  // the kept lines, oldest first, one per line

 private:
  const Clock& clock_;
  bool echo_;
  std::size_t keep_;
  std::deque<std::string> recent_;
  std::uint64_t digest_ = 0xCBF29CE484222325ULL;  // FNV-1a offset basis
  std::uint64_t lines_ = 0;
};

// "12.345678s": simulated monotonic time, for traces and reports.
std::string format_time(Nanos t);

}  // namespace ledger::simulator
