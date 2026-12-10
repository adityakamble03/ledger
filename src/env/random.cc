#include "env/random.h"

#include <limits>

#include "common/assert.h"

namespace ledger {
namespace {

constexpr std::uint64_t rotl(std::uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

constexpr std::uint64_t splitmix64_next(std::uint64_t& state) {
  std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

}  // namespace

std::uint64_t Random::uniform(std::uint64_t bound) {
  LEDGER_ASSERT(bound > 0);
  // 2^64 is not a multiple of `bound` in general, so plain `r % bound` favours
  // small results. Reject the lowest (2^64 mod bound) raw values; the rest
  // split into equally sized residue classes.
  const std::uint64_t threshold = (std::uint64_t{0} - bound) % bound;  // == 2^64 mod bound
  for (;;) {
    const std::uint64_t r = next_u64();
    if (r >= threshold) return r % bound;
  }
}

std::int64_t Random::range(std::int64_t lo, std::int64_t hi) {
  LEDGER_ASSERT(lo <= hi);
  // hi - lo computed mod 2^64; exact because lo <= hi.
  const std::uint64_t span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo);
  const std::uint64_t offset =
      span == std::numeric_limits<std::uint64_t>::max() ? next_u64() : uniform(span + 1);
  // Unsigned-to-signed conversion is modular (well-defined since C++20).
  return static_cast<std::int64_t>(static_cast<std::uint64_t>(lo) + offset);
}

bool Random::chance(std::uint64_t numerator, std::uint64_t denominator) {
  LEDGER_ASSERT(denominator > 0 && numerator <= denominator);
  return uniform(denominator) < numerator;
}

Xoshiro256::Xoshiro256(std::uint64_t seed) {
  // SplitMix64 is a bijection applied to a counter, so four consecutive outputs
  // are never all zero: the all-zero state (xoshiro's one invalid state) cannot occur.
  std::uint64_t sm = seed;
  for (std::uint64_t& word : s_) word = splitmix64_next(sm);
}

std::uint64_t Xoshiro256::next_u64() {
  const std::uint64_t result = rotl(s_[1] * 5, 7) * 9;
  const std::uint64_t t = s_[1] << 17;
  s_[2] ^= s_[0];
  s_[3] ^= s_[1];
  s_[1] ^= s_[2];
  s_[0] ^= s_[3];
  s_[2] ^= t;
  s_[3] = rotl(s_[3], 45);
  return result;
}

}  // namespace ledger
