#include "common/planted_bugs.h"

#include <gtest/gtest.h>

#include <cstdlib>

namespace ledger::planted {
namespace {

bool bug_set_from_environment() {
  const char* value = std::getenv("LEDGER_PLANTED_BUG");
  return value != nullptr && *value != '\0';
}

TEST(PlantedBugsTest, EveryBugIsOffByDefault) {
  if (bug_set_from_environment()) GTEST_SKIP() << "LEDGER_PLANTED_BUG is set";
  for (int b = kFirstBug; b <= kLastBug; ++b) EXPECT_FALSE(is_active(static_cast<Bug>(b))) << "B" << b;
}

TEST(PlantedBugsTest, AScopedBugIsOnOnlyInsideItsScope) {
  if (!kCompiledIn) GTEST_SKIP() << "built with LEDGER_PLANTED_BUGS=OFF";
  if (bug_set_from_environment()) GTEST_SKIP() << "LEDGER_PLANTED_BUG is set";
  {
    const ScopedBug bug(Bug::kRetryFailedSync);
    EXPECT_TRUE(LEDGER_PLANTED(kRetryFailedSync));
    EXPECT_FALSE(LEDGER_PLANTED(kAckBeforeSync));
  }
  EXPECT_FALSE(LEDGER_PLANTED(kRetryFailedSync));
}

}  // namespace
}  // namespace ledger::planted
