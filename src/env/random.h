#pragma once

#include <cstdint>

namespace ledger {

// The only source of randomness.
//
// Every helper is built on next_u64() with integer arithmetic only, so a seed
// yields the same sequence with every compiler and standard library.
// std::uniform_int_distribution and friends are implementation-defined (their
// output differs between libstdc++, libc++ and MSVC), which would silently break
// seed replay, so they are banned (DESIGN.md §7.1, rule R5). Probabilities are
// integer ratios: there is no floating-point API (rule R6).
class Random {
 public:
  virtual ~Random() = default;

  virtual std::uint64_t next_u64() = 0;

  // Uniform in [0, bound). Requires bound > 0. Unbiased: uses rejection sampling.
  std::uint64_t uniform(std::uint64_t bound);

  // Uniform in [lo, hi], both ends included. Requires lo <= hi.
  std::int64_t range(std::int64_t lo, std::int64_t hi);

  // True with probability numerator / denominator.
  // Requires 0 < denominator and numerator <= denominator.
  bool chance(std::uint64_t numerator, std::uint64_t denominator);
};

// xoshiro256** 1.0 (Blackman & Vigna), with its state expanded from a 64-bit
// seed by SplitMix64. Fast, with 256 bits of state; NOT cryptographically secure.
//
// The output stream for a given seed is pinned by a golden test. Changing it
// would make every recorded failing seed unreplayable.
//
//   production: Xoshiro256(os_entropy_seed())   (env/system_random.h)
//   simulation: Xoshiro256(run_seed)
class Xoshiro256 final : public Random {
 public:
  explicit Xoshiro256(std::uint64_t seed);

  std::uint64_t next_u64() override;

 private:
  std::uint64_t s_[4];
};

}  // namespace ledger
