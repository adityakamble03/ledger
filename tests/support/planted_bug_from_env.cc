// LEDGER_PLANTED_BUG=N turns on planted bug BN (DESIGN.md §8.1) for the whole
// test run, before any test starts. bench/time_to_find.py uses it to ask
// whether the unit tests catch each planted bug at all.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "common/planted_bugs.h"

namespace {

const bool kPlantedBugFromEnv = [] {
  namespace planted = ledger::planted;
  const char* value = std::getenv("LEDGER_PLANTED_BUG");
  if (value == nullptr || *value == '\0') return false;
  char* end = nullptr;
  const long n = std::strtol(value, &end, 10);
  if (*end != '\0' || n < planted::kFirstBug || n > planted::kLastBug || !planted::kCompiledIn) {
    std::fprintf(stderr, "LEDGER_PLANTED_BUG=%s: expected %d..%d in a build with LEDGER_PLANTED_BUGS=ON\n",
                 value, planted::kFirstBug, planted::kLastBug);
    std::exit(2);
  }
  planted::activate(static_cast<planted::Bug>(n));
  std::fprintf(stderr, "planted bug B%ld is ON for this test run\n", n);
  return true;
}();

}  // namespace
