#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "env/random.h"

namespace ledger::simulator {

// Adaptive fault scheduling (DESIGN.md §10). A run is cut into segments of
// kSegmentEvents events, and a scheduler picks one arm for each segment.
//
// An arm is a set of fault classes, one bit each. While a class is off, its
// faults do not strike; while it is on, they strike at the rates the uniform
// mode drew from the seed. So the arm with every class on is the uniform mode.
using Arm = std::uint8_t;
inline constexpr Arm kArmNetwork = 1;  // drops and duplicates
inline constexpr Arm kArmCrashes = 2;  // server crashes, also during recovery
inline constexpr Arm kArmDisk = 4;     // read, write and sync errors
inline constexpr Arm kArmClock = 8;    // wall-clock jumps
inline constexpr std::size_t kArmCount = 16;
inline constexpr Arm kAllFaults = kArmCount - 1;
inline constexpr std::uint64_t kSegmentEvents = 100;

std::string describe_arm(Arm arm);  // "crashes+disk", or "none"

// What a segment made the system do. A segment is rewarded if no earlier
// segment of the campaign had the same signature.
struct Signature {
  std::uint32_t recovery_path = 0;  // set of kRecovered.. bits
  std::uint32_t wal_bucket = 0;     // bit width of (records after the snapshot + 1); 0 = server down
  std::uint32_t statuses = 0;       // set of the reply statuses released, one bit each

  static constexpr std::uint32_t kRecovered = 1;
  static constexpr std::uint32_t kFromSnapshot = 2;
  static constexpr std::uint32_t kTornTail = 4;
  static constexpr std::uint32_t kRecoveryFailed = 8;
  static constexpr std::uint32_t kRefusedToStart = 16;

  friend auto operator<=>(const Signature&, const Signature&) = default;
};

class ArmScheduler {
 public:
  virtual ~ArmScheduler() = default;
  virtual Arm next() = 0;                                  // the arm for the next segment
  virtual void observe(Arm arm, const Signature& seen) = 0;  // that segment ended
};

// UCB1 (Auer, Cesa-Bianchi and Fischer, 2002) on the novelty of signatures.
// Every arm is tried once, in random order, before any is repeated; ties are
// broken at random. Integer arithmetic only (DESIGN.md §7.1, rule R6).
class UcbScheduler final : public ArmScheduler {
 public:
  struct ArmStats {
    std::uint64_t pulls = 0;
    std::uint64_t rewards = 0;
  };

  explicit UcbScheduler(std::uint64_t seed) : rng_(seed) {}
  Arm next() override;
  void observe(Arm arm, const Signature& seen) override;
  const std::array<ArmStats, kArmCount>& arms() const { return arms_; }

 private:
  Xoshiro256 rng_;
  std::array<ArmStats, kArmCount> arms_{};
  std::uint64_t pulls_ = 0;
  std::set<Signature> seen_;
};

// The control for the bandit: the same segments and arms, each arm drawn
// uniformly, with nothing learned. The difference between the two is what
// the learning is worth, apart from switching faults in the middle of a run.
class RandomArmScheduler final : public ArmScheduler {
 public:
  explicit RandomArmScheduler(std::uint64_t seed) : rng_(seed) {}
  Arm next() override { return static_cast<Arm>(rng_.uniform(kArmCount)); }
  void observe(Arm, const Signature&) override {}

 private:
  Xoshiro256 rng_;
};

// Replays recorded arms, so that one run of a campaign can be replayed alone.
class FixedArms final : public ArmScheduler {
 public:
  explicit FixedArms(std::vector<Arm> arms) : arms_(std::move(arms)) {}
  Arm next() override;  // after the last recorded arm: kAllFaults
  void observe(Arm, const Signature&) override {}

 private:
  std::vector<Arm> arms_;
  std::size_t used_ = 0;
};

// One hex digit per segment: how a replay command writes the arms of a run.
std::string encode_arms(const std::vector<Arm>& arms);
std::optional<std::vector<Arm>> decode_arms(std::string_view text);

// Fixed point with 16 fractional bits. Exposed for tests.
std::uint64_t log2_q16(std::uint64_t n);       // floor of log2(n); requires n > 0
std::uint64_t integer_sqrt(std::uint64_t n);   // floor
// UCB1's index: rewards / pulls + sqrt(2 ln(total_pulls) / pulls).
std::uint64_t ucb1_index_q16(std::uint64_t rewards, std::uint64_t pulls, std::uint64_t total_pulls);

}  // namespace ledger::simulator
