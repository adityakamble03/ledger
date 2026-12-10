// ledger_sim: runs deterministic simulations of the ledger (DESIGN.md §8).
//
//   ledger_sim --seed=17            one seed, with a one-line summary
//   ledger_sim --seed=17 --trace    the same run, printing every event
//   ledger_sim --seeds=1..1000      many seeds; prints only failures and a summary
//
// Exit status: 0 if every seed passed, 1 if any failed, 2 on a usage error.
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "simulator/simulator.h"
#include "simulator/trace.h"

namespace {

using ledger::simulator::RunResult;
using ledger::simulator::RunStats;

constexpr const char* kUsage =
    "usage: ledger_sim (--seed=N | --seeds=A..B) [--trace] [--verbose] [--stop-on-failure]\n"
    "  --seed=N           run seed N\n"
    "  --seeds=A..B       run seeds A through B\n"
    "  --trace            print every event (single seed only)\n"
    "  --verbose          print a summary line for every seed\n"
    "  --stop-on-failure  stop at the first failing seed\n";

bool parse_u64(std::string_view s, std::uint64_t& out) {
  const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), out);
  return error == std::errc{} && end == s.data() + s.size();
}

std::string summary_line(const RunResult& r) {
  const RunStats& s = r.stats;
  char buf[512];
  std::snprintf(buf, sizeof buf,
                "seed %llu %s  events=%llu sim=%s ops=%llu retries=%llu crashes=%llu power-losses=%llu "
                "torn-tails=%llu disk-errors=%llu clock-jumps=%llu bit-flips=%llu%s%s digest=%016llx",
                static_cast<unsigned long long>(r.seed), r.passed() ? "PASS" : "FAIL",
                static_cast<unsigned long long>(s.events), ledger::simulator::format_time(s.sim_time).c_str(),
                static_cast<unsigned long long>(s.operations), static_cast<unsigned long long>(s.retries),
                static_cast<unsigned long long>(s.crashes), static_cast<unsigned long long>(s.power_losses),
                static_cast<unsigned long long>(s.torn_tails), static_cast<unsigned long long>(s.disk_error_exits),
                static_cast<unsigned long long>(s.clock_jumps), static_cast<unsigned long long>(s.bit_flips),
                s.stopped_on_corruption ? " stopped-on-detected-corruption" : "",
                s.healed ? " healed" : "", static_cast<unsigned long long>(r.digest));
  return buf;
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t first = 0;
  std::uint64_t last = 0;
  bool have_seeds = false;
  ledger::simulator::RunOptions options;
  bool verbose = false;
  bool stop_on_failure = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg.starts_with("--seed=")) {
      if (!parse_u64(arg.substr(7), first)) return std::fputs(kUsage, stderr), 2;
      last = first;
      have_seeds = true;
    } else if (arg.starts_with("--seeds=")) {
      const std::string_view range = arg.substr(8);
      const std::size_t dots = range.find("..");
      if (dots == std::string_view::npos || !parse_u64(range.substr(0, dots), first) ||
          !parse_u64(range.substr(dots + 2), last) || last < first) {
        return std::fputs(kUsage, stderr), 2;
      }
      have_seeds = true;
    } else if (arg == "--trace") {
      options.echo_trace = true;
    } else if (arg == "--verbose") {
      verbose = true;
    } else if (arg == "--stop-on-failure") {
      stop_on_failure = true;
    } else {
      return std::fputs(kUsage, stderr), 2;
    }
  }
  if (!have_seeds || (options.echo_trace && first != last)) return std::fputs(kUsage, stderr), 2;
  if (first == last) verbose = true;

  std::uint64_t passed = 0;
  std::uint64_t failed = 0;
  std::uint64_t corruption_stops = 0;
  RunStats total;
  for (std::uint64_t seed = first;; ++seed) {
    const RunResult r = ledger::simulator::run_simulation(seed, options);
    if (verbose || !r.passed()) std::printf("%s\n", summary_line(r).c_str());
    if (!r.passed()) std::printf("%s\n", r.report.c_str());
    (r.passed() ? passed : failed) += 1;
    if (r.stats.stopped_on_corruption) ++corruption_stops;
    total.events += r.stats.events;
    total.operations += r.stats.operations;
    total.crashes += r.stats.crashes;
    total.power_losses += r.stats.power_losses;
    total.torn_tails += r.stats.torn_tails;
    total.restarts += r.stats.restarts;
    std::fflush(stdout);
    if (seed == last || (stop_on_failure && !r.passed())) break;
  }
  std::printf(
      "%llu seeds: %llu passed, %llu failed (%llu stopped on detected corruption). Totals: %llu events, "
      "%llu operations, %llu crashes (%llu with power loss), %llu recoveries, %llu torn tails truncated.\n",
      static_cast<unsigned long long>(passed + failed), static_cast<unsigned long long>(passed),
      static_cast<unsigned long long>(failed), static_cast<unsigned long long>(corruption_stops),
      static_cast<unsigned long long>(total.events), static_cast<unsigned long long>(total.operations),
      static_cast<unsigned long long>(total.crashes), static_cast<unsigned long long>(total.power_losses),
      static_cast<unsigned long long>(total.restarts), static_cast<unsigned long long>(total.torn_tails));
  return failed == 0 ? 0 : 1;
}
