#include "simulator/arm_scheduler.h"

#include <bit>

#include "common/assert.h"

namespace ledger::simulator {

std::string describe_arm(Arm arm) {
  std::string s;
  auto add = [&](Arm bit, const char* name) {
    if ((arm & bit) == 0) return;
    if (!s.empty()) s += '+';
    s += name;
  };
  add(kArmNetwork, "network");
  add(kArmCrashes, "crashes");
  add(kArmDisk, "disk");
  add(kArmClock, "clock");
  return s.empty() ? "none" : s;
}

std::uint64_t log2_q16(std::uint64_t n) {
  LEDGER_ASSERT(n > 0);
  const auto whole = static_cast<unsigned>(std::bit_width(n)) - 1;
  // x = n / 2^whole in [1, 2), with 31 fractional bits. Squaring x doubles its
  // logarithm; each time the square reaches 2, the next bit of the log is 1.
  std::uint64_t x = whole <= 31 ? n << (31 - whole) : n >> (whole - 31);
  std::uint64_t result = whole;
  for (int bit = 0; bit < 16; ++bit) {
    x = (x * x) >> 31;
    result <<= 1;
    if (x >= (std::uint64_t{1} << 32)) {
      x >>= 1;
      result |= 1;
    }
  }
  return result;
}

std::uint64_t integer_sqrt(std::uint64_t n) {
  std::uint64_t root = 0;
  for (std::uint64_t bit = std::uint64_t{1} << 31; bit != 0; bit >>= 1) {
    const std::uint64_t candidate = root | bit;
    if (candidate * candidate <= n) root = candidate;
  }
  return root;
}

std::uint64_t ucb1_index_q16(std::uint64_t rewards, std::uint64_t pulls, std::uint64_t total_pulls) {
  LEDGER_ASSERT(pulls > 0 && rewards <= pulls && pulls <= total_pulls && total_pulls < (std::uint64_t{1} << 40));
  constexpr std::uint64_t kTwoLn2Q16 = 90'852;  // 2 * ln(2) * 2^16
  const std::uint64_t two_ln_q16 = (log2_q16(total_pulls) * kTwoLn2Q16) >> 16;
  // sqrt(v * 2^32) = sqrt(v) * 2^16
  return (rewards << 16) / pulls + integer_sqrt((two_ln_q16 << 16) / pulls);
}

Arm UcbScheduler::next() {
  std::vector<Arm> best;
  std::uint64_t best_index = 0;
  for (std::size_t i = 0; i < kArmCount; ++i) {
    const std::uint64_t index =
        arms_[i].pulls == 0 ? UINT64_MAX : ucb1_index_q16(arms_[i].rewards, arms_[i].pulls, pulls_);
    if (best.empty() || index > best_index) {
      best.clear();
      best_index = index;
    }
    if (index == best_index) best.push_back(static_cast<Arm>(i));
  }
  return best[static_cast<std::size_t>(rng_.uniform(best.size()))];
}

void UcbScheduler::observe(Arm arm, const Signature& seen) {
  LEDGER_ASSERT(arm < kArmCount);
  ++pulls_;
  ++arms_[arm].pulls;
  if (seen_.insert(seen).second) ++arms_[arm].rewards;
}

Arm FixedArms::next() { return used_ < arms_.size() ? arms_[used_++] : kAllFaults; }

std::string encode_arms(const std::vector<Arm>& arms) {
  std::string text;
  for (const Arm arm : arms) {
    LEDGER_ASSERT(arm < kArmCount);
    text += "0123456789abcdef"[arm];
  }
  return text;
}

std::optional<std::vector<Arm>> decode_arms(std::string_view text) {
  std::vector<Arm> arms;
  for (const char c : text) {
    if (c >= '0' && c <= '9') {
      arms.push_back(static_cast<Arm>(c - '0'));
    } else if (c >= 'a' && c <= 'f') {
      arms.push_back(static_cast<Arm>(c - 'a' + 10));
    } else {
      return std::nullopt;
    }
  }
  if (arms.empty()) return std::nullopt;
  return arms;
}

}  // namespace ledger::simulator
