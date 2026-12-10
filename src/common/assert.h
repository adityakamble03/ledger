#pragma once

#include <cstdio>
#include <cstdlib>

// LEDGER_ASSERT checks internal invariants (programmer errors, not bad input).
// It is enabled in every build type, including release: a ledger that has
// detected its own corruption must stop, not keep running and persist it.
// Under simulation the abort surfaces as a failure with a replayable seed.
#define LEDGER_ASSERT(cond)                                          \
  do {                                                               \
    if (!(cond)) [[unlikely]] {                                      \
      ::ledger::detail::assert_fail(#cond, __FILE__, __LINE__);      \
    }                                                                \
  } while (0)

namespace ledger::detail {

[[noreturn]] inline void assert_fail(const char* expr, const char* file, int line) {
  std::fprintf(stderr, "LEDGER_ASSERT failed: %s (%s:%d)\n", expr, file, line);
  std::fflush(stderr);
  std::abort();
}

}  // namespace ledger::detail
