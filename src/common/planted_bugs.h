#pragma once

#include <cstdint>

// Planted bugs, for measuring how quickly each kind of testing finds a bug
// (DESIGN.md §8.1). Each one is a realistic mistake, written into the real code
// behind a switch. All are off unless a test harness turns one on:
//
//   ledger_sim --bug=N ...                 the simulator
//   LEDGER_PLANTED_BUG=N ledger_tests      the unit tests
//
// Build with -DLEDGER_PLANTED_BUGS=OFF and every LEDGER_PLANTED(...) check is
// the constant `false`, so the bugs are compiled out of the binary.
namespace ledger::planted {

enum class Bug : std::uint8_t {
  kNone = 0,
  kAckBeforeSync = 1,             // B1: reply before the group commit's sync
  kOnlyLoggedRepliesWait = 2,     // B2: a reply that logged nothing skips the release rule
  kRetryFailedSync = 3,           // B3: a failed fsync is retried ("fsyncgate")
  kUnpaddedSegmentNames = 4,      // B4: segment names not zero-padded, recovered in name order
  kKeyReuseIgnoresCurrency = 5,   // B5: the key-reuse check compares every field but currency
  kWallClockCommitDeadline = 6,   // B6: the group-commit deadline is on the wall clock
  kReplayCoveredRecord = 7,       // B7 (held out): recovery replays the record the snapshot covers
};

inline constexpr int kFirstBug = 1;
inline constexpr int kLastBug = 7;

#ifdef LEDGER_PLANTED_BUGS
inline constexpr bool kCompiledIn = true;

// One process-wide switch. Single-threaded by design (DESIGN.md §7.1, R3).
inline Bug& active_bug() {
  static Bug bug = Bug::kNone;
  return bug;
}
inline bool is_active(Bug bug) { return active_bug() == bug; }
inline void activate(Bug bug) { active_bug() = bug; }
#else
inline constexpr bool kCompiledIn = false;
constexpr bool is_active(Bug) { return false; }
inline void activate(Bug) {}
#endif

// The bug that is on, or kNone.
inline Bug active() {
#ifdef LEDGER_PLANTED_BUGS
  return active_bug();
#else
  return Bug::kNone;
#endif
}

// Turns a bug on for the lifetime of the object (tests).
class ScopedBug {
 public:
  explicit ScopedBug(Bug bug) : previous_(active()) { activate(bug); }
  ~ScopedBug() { activate(previous_); }
  ScopedBug(const ScopedBug&) = delete;
  ScopedBug& operator=(const ScopedBug&) = delete;

 private:
  Bug previous_;
};

}  // namespace ledger::planted

#define LEDGER_PLANTED(bug) (::ledger::planted::is_active(::ledger::planted::Bug::bug))
