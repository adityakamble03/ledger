// ledger_sim: runs deterministic simulations of the ledger (DESIGN.md §8).
//
//   ledger_sim --seed=17            one seed, with a one-line summary
//   ledger_sim --seed=17 --trace    the same run, printing every event
//   ledger_sim --seeds=1..1000      many seeds; prints only failures and a summary
//   ledger_sim --seeds=1..1000 --bug=3 --faults=uniform --csv
//                                   planted bug B3, every fault on; one CSV line per
//                                   seed (bench/time_to_find.py reads these)
//   ledger_sim --seeds=1..1000 --faults=bandit
//                                   a UCB1 bandit switches faults (DESIGN.md §10). It learns
//                                   from seed to seed, and starts again after each failure
//
// Exit status: 0 if every seed passed, 1 if any failed, 2 on a usage error.
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/planted_bugs.h"
#include "simulator/arm_scheduler.h"
#include "simulator/simulator.h"
#include "simulator/trace.h"

namespace {

using ledger::simulator::RunResult;
using ledger::simulator::RunStats;

constexpr const char* kUsage =
    "usage: ledger_sim (--seed=N | --seeds=A..B) [--trace] [--verbose] [--stop-on-failure]\n"
    "                  [--faults=swarm|uniform|none|random-arms|bandit] [--arms=HEX] [--bug=N] [--csv]\n"
    "  --seed=N           run seed N\n"
    "  --seeds=A..B       run seeds A through B\n"
    "  --trace            print every event (single seed only)\n"
    "  --verbose          print a summary line for every seed\n"
    "  --stop-on-failure  stop at the first failing seed\n"
    "  --faults=MODE      swarm (default): each seed picks its faults; uniform: every\n"
    "                     fault on in every seed; none: no faults; bandit: a bandit\n"
    "                     switches faults on and off, learning from seed to seed until a\n"
    "                     failure; random-arms: they are switched at random\n"
    "  --arms=HEX         with bandit or random-arms and a single seed: the recorded\n"
    "                     choices of a run, as printed by its replay command\n"
    "  --bug=N            turn on planted bug BN, 1..7 (DESIGN.md section 8.1)\n"
    "  --csv              one line per seed: seed,faults,bug,result,invariant,events,sim_ns\n";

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

// What a bandit did in the last campaign: how often it chose each arm, and how
// often that produced new behaviour. Prints nothing for other schedulers.
void print_arms(const ledger::simulator::ArmScheduler* scheduler) {
  namespace sim = ledger::simulator;
  const auto* bandit = dynamic_cast<const sim::UcbScheduler*>(scheduler);
  if (bandit == nullptr) return;
  std::printf("Bandit, last campaign:\n");
  std::uint64_t segments = 0;
  std::uint64_t novel = 0;
  for (std::size_t i = 0; i < sim::kArmCount; ++i) {
    const sim::UcbScheduler::ArmStats& arm = bandit->arms()[i];
    segments += arm.pulls;
    novel += arm.rewards;
    std::printf("  %-26s %8llu segments, %8llu novel\n", sim::describe_arm(static_cast<sim::Arm>(i)).c_str(),
                static_cast<unsigned long long>(arm.pulls), static_cast<unsigned long long>(arm.rewards));
  }
  std::printf("  %-26s %8llu segments, %8llu novel\n", "all", static_cast<unsigned long long>(segments),
              static_cast<unsigned long long>(novel));
}

}  // namespace

int main(int argc, char** argv) {
  std::uint64_t first = 0;
  std::uint64_t last = 0;
  bool have_seeds = false;
  ledger::simulator::RunOptions options;
  bool verbose = false;
  bool stop_on_failure = false;
  bool csv = false;
  std::uint64_t bug = 0;
  std::optional<std::vector<ledger::simulator::Arm>> arms;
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
    } else if (arg == "--csv") {
      csv = true;
    } else if (arg.starts_with("--faults=")) {
      const std::string_view mode = arg.substr(9);
      if (mode == "swarm") {
        options.faults = ledger::simulator::FaultMode::kSwarm;
      } else if (mode == "uniform") {
        options.faults = ledger::simulator::FaultMode::kUniform;
      } else if (mode == "none") {
        options.faults = ledger::simulator::FaultMode::kNone;
      } else if (mode == "random-arms") {
        options.faults = ledger::simulator::FaultMode::kRandomArms;
      } else if (mode == "bandit") {
        options.faults = ledger::simulator::FaultMode::kBandit;
      } else {
        return std::fputs(kUsage, stderr), 2;
      }
    } else if (arg.starts_with("--arms=")) {
      arms = ledger::simulator::decode_arms(arg.substr(7));
      if (!arms) return std::fputs(kUsage, stderr), 2;
    } else if (arg.starts_with("--bug=")) {
      namespace planted = ledger::planted;
      if (!parse_u64(arg.substr(6), bug) || bug < planted::kFirstBug || bug > planted::kLastBug) {
        return std::fputs(kUsage, stderr), 2;
      }
      if (!planted::kCompiledIn) {
        return std::fputs("ledger_sim: built with LEDGER_PLANTED_BUGS=OFF; --bug is unavailable\n", stderr), 2;
      }
      planted::activate(static_cast<planted::Bug>(bug));
    } else {
      return std::fputs(kUsage, stderr), 2;
    }
  }
  if (!have_seeds || (options.echo_trace && first != last)) return std::fputs(kUsage, stderr), 2;
  const bool segmented = ledger::simulator::is_segmented(options.faults);
  if (arms && (!segmented || first != last)) return std::fputs(kUsage, stderr), 2;
  if (first == last && !csv) verbose = true;

  std::uint64_t passed = 0;
  std::uint64_t failed = 0;
  std::uint64_t corruption_stops = 0;
  RunStats total;
  // The segmented modes learn across the runs of a campaign, which ends at the
  // first failure: the next run starts a new campaign that knows nothing.
  std::unique_ptr<ledger::simulator::ArmScheduler> scheduler;
  if (arms) scheduler = std::make_unique<ledger::simulator::FixedArms>(*arms);
  for (std::uint64_t seed = first;; ++seed) {
    if (segmented && !scheduler) scheduler = ledger::simulator::make_scheduler(options.faults, seed);
    options.scheduler = scheduler.get();
    const RunResult r = ledger::simulator::run_simulation(seed, options);
    if (csv) {
      std::printf("%llu,%s,%llu,%s,%s,%llu,%lld\n", static_cast<unsigned long long>(seed),
                  ledger::simulator::to_string(options.faults), static_cast<unsigned long long>(bug),
                  r.passed() ? (r.stats.stopped_on_corruption ? "pass-stopped" : "pass") : "fail",
                  r.passed() ? "" : r.failure->invariant.c_str(), static_cast<unsigned long long>(r.stats.events),
                  static_cast<long long>(r.stats.sim_time));
    } else {
      if (verbose || !r.passed()) std::printf("%s\n", summary_line(r).c_str());
      if (!r.passed()) std::printf("%s\n", r.report.c_str());
    }
    if (!r.passed()) scheduler.reset();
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
  if (csv) return failed == 0 ? 0 : 1;
  std::printf(
      "%llu seeds: %llu passed, %llu failed (%llu stopped on detected corruption). Totals: %llu events, "
      "%llu operations, %llu crashes (%llu with power loss), %llu recoveries, %llu torn tails truncated.\n",
      static_cast<unsigned long long>(passed + failed), static_cast<unsigned long long>(passed),
      static_cast<unsigned long long>(failed), static_cast<unsigned long long>(corruption_stops),
      static_cast<unsigned long long>(total.events), static_cast<unsigned long long>(total.operations),
      static_cast<unsigned long long>(total.crashes), static_cast<unsigned long long>(total.power_losses),
      static_cast<unsigned long long>(total.restarts), static_cast<unsigned long long>(total.torn_tails));
  if (first != last) print_arms(scheduler.get());
  return failed == 0 ? 0 : 1;
}
