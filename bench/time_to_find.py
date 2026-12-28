#!/usr/bin/env python3
"""Time-to-find for the planted bugs (DESIGN.md section 8.1).

For each planted bug, four detectors are asked whether, and how fast, they
find it: the unit tests, and the simulator with no faults, with every fault
on (uniform), with per-seed fault selection (swarm, the default), and with
faults switched during the run, at random (random-arms) or by a bandit
(bandit, section 10).

Time-to-find is measured in simulator events, which are deterministic and do
not depend on the machine. A campaign runs seeds in order, adding each run's
events (a failing run counts up to its violation), until a run fails; the
next campaign starts at the next seed. Runs are independent, so campaigns are
independent samples of time-to-find. The bandit learns across the runs of one
campaign and forgets everything at the next. Seconds are approximate: events divided
by the events per second measured in the same sweep.

Usage:
  python bench/time_to_find.py [--preset=release] [--seeds=10000] [--bugs=1-7]
                               [--modes=none,uniform,swarm,random-arms,bandit] [--jobs=N] [--out=bench/results]

Writes <out>/time_to_find.md (tables), <out>/time_to_find.json (every number)
and <out>/raw/*.csv (one line per run; not committed: rerun to regenerate).
Exit status: 0 on success, 1 if the no-bug control failed, 2 on a usage error.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import math
import os
import pathlib
import platform
import random
import re
import subprocess
import sys
import time
from collections import Counter
from dataclasses import dataclass

ROOT = pathlib.Path(__file__).resolve().parent.parent
MODES = ("none", "uniform", "swarm", "random-arms", "bandit")
MODE_LABEL = {"none": "no faults", "uniform": "uniform faults", "swarm": "swarm faults",
              "random-arms": "random arms", "bandit": "bandit"}
# A run depends on the campaign's earlier runs, so a sweep cannot be cut into chunks.
SEQUENTIAL_MODES = ("random-arms", "bandit")
BOOTSTRAP_RESAMPLES = 1_000
CHUNK = 100  # seeds per ledger_sim process
UNIT_TEST_FILTER = "-SimulatorTest.*:PlantedBugsTest.*"

BUG_NAMES = {
    1: "reply before the sync",
    2: "only replies that logged a command wait for the sync",
    3: "a failed fsync is retried (fsyncgate)",
    4: "unpadded segment names, recovered in name order",
    5: "the key-reuse check ignores the currency",
    6: "group-commit deadline on the wall clock",
    7: "recovery replays the record the snapshot covers (held out)",
}


@dataclass
class Run:
    seed: int
    result: str  # pass, pass-stopped (detected injected corruption), fail
    invariant: str
    events: int
    approx: bool = False  # events estimated from the trace (the run aborted)


def binary(build_dir: pathlib.Path, sub: str, name: str) -> pathlib.Path:
    for candidate in (name + ".exe", name):
        path = build_dir / sub / candidate
        if path.exists():
            return path
    sys.exit(f"{name} not found under {build_dir}; run: cmake --preset <preset> && cmake --build --preset <preset>")


def sim_args(sim: pathlib.Path, bug: int, mode: str) -> list[str]:
    return [str(sim), f"--faults={mode}", "--csv"] + ([f"--bug={bug}"] if bug else [])


def parse_csv(text: str) -> list[Run]:
    runs = []
    for line in text.splitlines():
        fields = line.split(",")
        if len(fields) != 7 or not fields[0].isdigit():
            continue
        runs.append(Run(seed=int(fields[0]), result=fields[3], invariant=fields[4], events=int(fields[5])))
    return runs


def trace_events(sim: pathlib.Path, bug: int, mode: str, seed: int) -> int:
    """An aborted run prints no CSV line. Estimate its events from its trace."""
    args = [str(sim), f"--seed={seed}", f"--faults={mode}", "--trace"] + ([f"--bug={bug}"] if bug else [])
    r = subprocess.run(args, capture_output=True, text=True)
    return max(1, len(r.stdout.splitlines()) - 1)


def run_chunk(sim: pathlib.Path, bug: int, mode: str, first: int, last: int) -> tuple[list[Run], float]:
    runs: list[Run] = []
    seconds = 0.0
    next_seed = first
    while next_seed <= last:
        start = time.perf_counter()
        r = subprocess.run(sim_args(sim, bug, mode) + [f"--seeds={next_seed}..{last}"], capture_output=True, text=True)
        seconds += time.perf_counter() - start
        got = [run for run in parse_csv(r.stdout) if run.seed >= next_seed]
        runs.extend(got)
        done = got[-1].seed if got else next_seed - 1
        if r.returncode in (0, 1) and done == last:
            break
        # The process died (LEDGER_ASSERT aborts): the seed after the last line did it.
        crashed = done + 1
        if mode in SEQUENTIAL_MODES:
            raise RuntimeError(f"B{bug}, {mode}: seed {crashed} aborted; its trace needs the arms of its campaign, "
                               "so its events cannot be estimated")
        runs.append(Run(seed=crashed, result="fail", invariant="assert",
                        events=trace_events(sim, bug, mode, crashed), approx=True))
        next_seed = crashed + 1
    return runs, seconds


def submit(sim: pathlib.Path, bug: int, mode: str, seeds: int, pool) -> list:
    chunk = seeds if mode in SEQUENTIAL_MODES else CHUNK
    return [pool.submit(run_chunk, sim, bug, mode, first, min(first + chunk - 1, seeds))
            for first in range(1, seeds + 1, chunk)]


def collect(futures: list, seeds: int) -> dict:
    runs: list[Run] = []
    seconds = 0.0
    for f in futures:
        chunk_runs, chunk_seconds = f.result()
        runs.extend(chunk_runs)
        seconds += chunk_seconds
    runs.sort(key=lambda r: r.seed)
    assert [r.seed for r in runs] == list(range(1, seeds + 1)), "missing or duplicate seeds"
    return {"runs": runs, "seconds": seconds}


def nearest_rank(sorted_values: list[int], p: float) -> int:
    return sorted_values[max(0, math.ceil(p / 100 * len(sorted_values)) - 1)]


def summarize(runs: list[Run], seconds: float) -> dict:
    total_events = sum(r.events for r in runs)
    campaigns, spent = [], 0
    for r in runs:
        spent += r.events
        if r.result == "fail":
            campaigns.append(spent)
            spent = 0
    ordered = sorted(campaigns)
    rate = total_events / seconds if seconds > 0 else 0.0
    out = {
        "seeds": len(runs),
        "found": len(campaigns),
        "invariants": dict(Counter(r.invariant for r in runs if r.result == "fail").most_common()),
        "first_failing_seed": next((r.seed for r in runs if r.result == "fail"), None),
        "stopped_on_corruption": sum(r.result == "pass-stopped" for r in runs),
        "approximate_runs": sum(r.approx for r in runs),
        "total_events": total_events,
        "seconds": round(seconds, 2),
        "events_per_second": round(rate),
        "campaign_events": campaigns,
        "unfinished_events": spent,
    }
    if ordered:
        out["median_events"] = nearest_rank(ordered, 50)
        out["p90_events"] = nearest_rank(ordered, 90)
        out["max_events"] = ordered[-1]
        out["median_seconds"] = round(out["median_events"] / rate, 3) if rate else None
    return out


def median_ratio(a: list[int], b: list[int]) -> dict:
    """Median of a over median of b, with a 95% percentile-bootstrap interval."""
    def median(values: list[int]) -> int:
        return nearest_rank(sorted(values), 50)
    rng = random.Random(1)
    ratios = sorted(median(rng.choices(a, k=len(a))) / median(rng.choices(b, k=len(b)))
                    for _ in range(BOOTSTRAP_RESAMPLES))
    return {"ratio": median(a) / median(b), "low": nearest_rank(ratios, 2.5), "high": nearest_rank(ratios, 97.5)}


def unit_tests(tests: pathlib.Path, bug: int) -> dict:
    env = dict(os.environ, LEDGER_PLANTED_BUG=str(bug))
    start = time.perf_counter()
    r = subprocess.run([str(tests), f"--gtest_filter={UNIT_TEST_FILTER}"], env=env,
                       capture_output=True, text=True, timeout=3600)
    seconds = time.perf_counter() - start
    failed = sorted(set(re.findall(r"^\[  FAILED  \] ([A-Za-z][\w/.]*)", r.stdout, re.M)))
    crashed = None
    if r.returncode != 0 and not failed:
        running = re.findall(r"^\[ RUN      \] (\S+)", r.stdout, re.M)
        crashed = running[-1] if running else "(before any test)"
    return {"caught": bool(failed or crashed), "failed_tests": failed, "crashed_in": crashed,
            "seconds": round(seconds, 2)}


def run_text(args: list[str]) -> str:
    try:
        return subprocess.run(args, capture_output=True, text=True, timeout=60).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        return ""


def environment(build_dir: pathlib.Path, jobs: int) -> dict:
    cache = (build_dir / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    def cache_value(key: str) -> str:
        m = re.search(rf"^{key}:\w+=(.*)$", cache, re.M)
        return m.group(1) if m else ""
    compiler = run_text([cache_value("CMAKE_CXX_COMPILER"), "--version"]).splitlines()
    cpu = platform.processor()
    if sys.platform == "win32":
        cpu = run_text(["powershell", "-NoProfile", "-Command", "(Get-CimInstance Win32_Processor).Name"]) or cpu
    elif sys.platform == "darwin":
        cpu = run_text(["sysctl", "-n", "machdep.cpu.brand_string"]) or cpu
    elif pathlib.Path("/proc/cpuinfo").exists():
        m = re.search(r"^model name\s*:\s*(.*)$", pathlib.Path("/proc/cpuinfo").read_text(), re.M)
        cpu = m.group(1) if m else cpu
    # Inputs only: the reports in bench/results are this script's own output.
    dirty = bool(run_text(["git", "-C", str(ROOT), "status", "--porcelain", "--", "src", "tests", "tools",
                           "bench", "gateway", "CMakeLists.txt", ":(exclude)bench/results"]))
    return {
        "commit": run_text(["git", "-C", str(ROOT), "rev-parse", "--short", "HEAD"]) or "unknown",
        "uncommitted_changes": dirty,
        "build_type": cache_value("CMAKE_BUILD_TYPE"),
        "planted_bugs_compiled_in": cache_value("LEDGER_PLANTED_BUGS"),
        "compiler": compiler[0] if compiler else "unknown",
        "cpu": cpu.strip(),
        "logical_cpus": os.cpu_count(),
        "parallel_jobs": jobs,
        "os": platform.platform(terse=True),
    }


def fmt(n) -> str:
    return "–" if n is None else f"{n:,}"


def write_markdown(path: pathlib.Path, report: dict) -> None:
    env, args = report["environment"], report["arguments"]
    seeds, modes = args["seeds"], args["modes"]
    lines = [
        "# Time-to-find for the planted bugs",
        "",
        f"Generated by `python bench/time_to_find.py --preset={args['preset']} --seeds={seeds} "
        f"--bugs={args['bugs']} --modes={','.join(modes)} --jobs={env['parallel_jobs']}` "
        f"in {report['wall_seconds']:.0f} s. Method: DESIGN.md §8.1.",
        "",
        f"- Commit `{env['commit']}`" + (" with uncommitted changes" if env["uncommitted_changes"] else ""),
        f"- {env['cpu']}, {env['logical_cpus']} logical CPUs, {env['parallel_jobs']} parallel processes; {env['os']}",
        f"- {env['compiler']}, {env['build_type']}",
        f"- Seeds 1..{seeds} for every bug and fault mode",
        "",
        "## Control: no bug planted",
        "",
        "Every mode must pass every seed; otherwise a failure under a bug could not be blamed on the bug.",
        "",
        "| Faults | Failing seeds | Stopped on injected corruption | Events | Events/s |",
        "|---|---|---|---|---|",
    ]
    for mode in modes:
        c = report["control"][mode]
        lines.append(f"| {MODE_LABEL[mode]} | {c['found']} of {c['seeds']} | {c['stopped_on_corruption']} | "
                     f"{fmt(c['total_events'])} | {fmt(c['events_per_second'])} |")
    lines += ["", "## Which detectors find each bug", "",
              "Unit tests: does the suite (without the simulator tests) fail at all. "
              "Simulator: seeds whose run failed, out of all seeds run.", "",
              "| Bug | Unit tests | " + " | ".join(f"Simulator, {MODE_LABEL[m]}" for m in modes) + " |",
              "|---|---|" + "---|" * len(modes)]
    for bug in report["bugs"]:
        b = report["results"][str(bug)]
        unit = "caught" if b["unit_tests"]["caught"] else "**missed**"
        cells = []
        for mode in modes:
            s = b["simulator"][mode]
            cells.append(f"{s['found']} / {s['seeds']}" if s["found"] else f"**0 / {s['seeds']}**")
        lines.append(f"| B{bug}: {BUG_NAMES[bug]} | {unit} | " + " | ".join(cells) + " |")
    lines += ["", "## Time-to-find, in simulator events", "",
              "One campaign = seeds run in order until one fails. Nearest-rank percentiles over campaigns. "
              "Seconds: the median converted at the sweep's events/s on this machine (approximate).", "",
              "| Bug | Faults | Campaigns | Median | p90 | Max | Median ≈ seconds | Invariants violated |",
              "|---|---|---|---|---|---|---|---|"]
    for bug in report["bugs"]:
        for mode in modes:
            s = report["results"][str(bug)]["simulator"][mode]
            if not s["found"]:
                lines.append(f"| B{bug} | {MODE_LABEL[mode]} | 0 | not found in {fmt(s['total_events'])} events "
                             f"({s['seeds']} seeds) | | | | |")
                continue
            invariants = ", ".join(f"{k} ×{v}" for k, v in s["invariants"].items())
            lines.append(f"| B{bug} | {MODE_LABEL[mode]} | {s['found']} | {fmt(s['median_events'])} | {fmt(s['p90_events'])} | "
                         f"{fmt(s['max_events'])} | {s['median_seconds']} | {invariants} |")
    if report["bandit_ratios"]:
        others = list(next(iter(report["bandit_ratios"].values())))
        lines += ["", "## The bandit against each baseline", "",
                  "Median time-to-find of the bandit divided by the baseline's: below 1, the bandit is faster. In "
                  f"brackets, a 95% percentile-bootstrap interval ({BOOTSTRAP_RESAMPLES:,} resamples of the campaigns), "
                  "not corrected for the number of comparisons. Random arms is the control: the same segments, "
                  "with nothing learned.", "",
                  "| Bug | " + " | ".join(f"vs {MODE_LABEL[m]}" for m in others) + " |",
                  "|---|" + "---|" * len(others)]
        for bug, ratios in report["bandit_ratios"].items():
            cells = [f"{r['ratio']:.2f} ({r['low']:.2f}–{r['high']:.2f})" if r else "–" for r in ratios.values()]
            lines.append(f"| B{bug} | " + " | ".join(cells) + " |")
    lines += ["", "## Unit tests that fail with each bug", "", "| Bug | Tests |", "|---|---|"]
    for bug in report["bugs"]:
        u = report["results"][str(bug)]["unit_tests"]
        tests = ", ".join(f"`{t}`" for t in u["failed_tests"]) or "none"
        if u["crashed_in"]:
            tests += f"; the binary aborted in `{u['crashed_in']}`"
        lines.append(f"| B{bug} | {tests} |")
    approx = sum(s["approximate_runs"] for b in report["results"].values() for s in b["simulator"].values())
    if approx:
        lines += ["", f"{approx} runs aborted on `LEDGER_ASSERT`; their events are estimated from the trace."]
    path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def write_raw(directory: pathlib.Path, name: str, runs: list[Run]) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    with open(directory / f"{name}.csv", "w", encoding="utf-8", newline="\n") as f:
        f.write("seed,result,invariant,events,approx\n")
        for r in runs:
            f.write(f"{r.seed},{r.result},{r.invariant},{r.events},{int(r.approx)}\n")


def parse_bugs(spec: str) -> list[int]:
    bugs: set[int] = set()
    for part in spec.split(","):
        lo, _, hi = part.partition("-")
        bugs.update(range(int(lo), int(hi or lo) + 1))
    if not bugs or min(bugs) < 1 or max(bugs) > 7:
        raise argparse.ArgumentTypeError("bugs must be in 1..7")
    return sorted(bugs)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--preset", default="release")
    parser.add_argument("--seeds", type=int, default=10_000)
    parser.add_argument("--bugs", default="1-7")
    parser.add_argument("--modes", default=",".join(MODES))
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    parser.add_argument("--out", default=str(ROOT / "bench" / "results"))
    args = parser.parse_args()
    try:
        bugs = parse_bugs(args.bugs)
    except (ValueError, argparse.ArgumentTypeError) as e:
        parser.error(str(e))
    modes = [m for m in args.modes.split(",") if m]
    if not modes or any(m not in MODES for m in modes) or args.seeds < 1 or args.jobs < 1:
        parser.error("bad --modes, --seeds or --jobs")

    build_dir = ROOT / "build" / args.preset
    sim, tests = binary(build_dir, "src", "ledger_sim"), binary(build_dir, "tests", "ledger_tests")
    out = pathlib.Path(args.out)
    started = time.perf_counter()
    report = {"arguments": {"preset": args.preset, "seeds": args.seeds, "bugs": args.bugs, "modes": modes},
              "environment": environment(build_dir, args.jobs), "bugs": bugs, "control": {}, "results": {}}

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        # Queued first, since each is one long process; all sweeps share the pool.
        order = sorted(modes, key=lambda m: m not in SEQUENTIAL_MODES)
        futures = {(bug, mode): submit(sim, bug, mode, args.seeds, pool) for mode in order for bug in [0] + bugs}
        control_ok = True
        for mode in modes:
            swept = collect(futures[0, mode], args.seeds)
            write_raw(out / "raw", f"control-{mode}", swept["runs"])
            report["control"][mode] = summarize(swept["runs"], swept["seconds"])
            c = report["control"][mode]
            print(f"control, {MODE_LABEL[mode]}: {c['found']} failing of {c['seeds']} seeds", flush=True)
            control_ok = control_ok and c["found"] == 0
        for bug in bugs:
            unit = unit_tests(tests, bug)
            result = {"name": BUG_NAMES[bug], "unit_tests": unit, "simulator": {}}
            print(f"B{bug}: unit tests {'caught it' if unit['caught'] else 'missed it'}", flush=True)
            for mode in modes:
                swept = collect(futures[bug, mode], args.seeds)
                write_raw(out / "raw", f"B{bug}-{mode}", swept["runs"])
                s = summarize(swept["runs"], swept["seconds"])
                result["simulator"][mode] = s
                median = f", median {s['median_events']:,} events" if s["found"] else ""
                print(f"B{bug}: {MODE_LABEL[mode]} found it in {s['found']} of {s['seeds']} seeds{median}", flush=True)
            report["results"][str(bug)] = result

    report["bandit_ratios"] = {}
    if "bandit" in modes:
        for bug in bugs:
            sims = report["results"][str(bug)]["simulator"]
            mine = sims["bandit"]["campaign_events"]
            report["bandit_ratios"][str(bug)] = {
                m: median_ratio(mine, sims[m]["campaign_events"]) if mine and sims[m]["found"] else None
                for m in modes if m != "bandit"}

    report["wall_seconds"] = round(time.perf_counter() - started, 1)
    out.mkdir(parents=True, exist_ok=True)
    (out / "time_to_find.json").write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8", newline="\n")
    write_markdown(out / "time_to_find.md", report)
    print(f"wrote {out / 'time_to_find.md'} in {report['wall_seconds']:.0f} s")
    if not control_ok:
        print("CONTROL FAILED: a mode reports failures with no bug planted", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
