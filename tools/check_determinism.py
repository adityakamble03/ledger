#!/usr/bin/env python3
"""Determinism lint (DESIGN.md section 7.1, rules R1-R3).

The simulator can only control what goes through the Clock, Random, Disk and
Network interfaces. One stray std::chrono::system_clock::now() or std::thread
makes seeds stop replaying, and nothing fails loudly when that happens. So
direct access to the real world is banned everywhere in src/ except the
production implementations in src/env/system_*.

Layering is checked too (see LAYERING): each layer may include only the
layers below it, and production code (core, env, storage, server) never
includes the simulated environment (sim/) or the simulator (simulator/).

Usage:   python tools/check_determinism.py <src_dir>
Exit:    0 if clean, 1 if violations were found, 2 on usage error.
"""

import pathlib
import re
import sys

# (pattern, what to use instead)
BANNED = [
    (r"std::chrono::(system_clock|steady_clock|high_resolution_clock|utc_clock|file_clock)",
     "read time through Clock"),
    (r"\b(time|clock|gettimeofday|clock_gettime|timespec_get|QueryPerformanceCounter|GetTickCount\w*)\s*\(",
     "read time through Clock"),
    (r"\b(rand|srand|random|srandom|drand48|arc4random\w*)\s*\(",
     "draw randomness through Random"),
    (r"std::(random_device|mt19937\w*|minstd_rand\w*|default_random_engine|ranlux\w*|knuth_b)",
     "draw randomness through Random"),
    (r"\w+_distribution\b",
     "std distributions are implementation-defined; use Random::uniform/range/chance"),
    (r"#\s*include\s*<(fstream|filesystem)>",
     "do file I/O through Disk"),
    (r"std::(ifstream|ofstream|fstream|filesystem)\b|\b(fopen|freopen|fwrite|fread|fsync|fdatasync)\s*\(",
     "do file I/O through Disk"),
    (r"#\s*include\s*<(sys/socket\.h|netinet/\w+\.h|arpa/inet\.h|winsock2?\.h|ws2tcpip\.h)>",
     "send messages through Network"),
    (r"std::(thread|jthread|async)\b|#\s*include\s*<(thread|future)>",
     "single-threaded by design: simulate concurrency with events"),
    (r"\b(sleep_for|sleep_until|usleep|nanosleep)\b|\bSleep\s*\(",
     "never sleep: wait on simulated time"),
    (r"\b(getenv|secure_getenv)\s*\(",
     "configuration must be explicit, not read from the environment"),
]

# Layering: (directory prefix, forbidden include prefix)
LAYERING = [
    ("core/", "env/"), ("core/", "storage/"), ("core/", "server/"), ("core/", "sim/"), ("core/", "simulator/"),
    ("env/", "storage/"), ("env/", "server/"), ("env/", "sim/"), ("env/", "simulator/"),
    ("storage/", "server/"), ("storage/", "sim/"), ("storage/", "simulator/"),
    ("server/", "sim/"), ("server/", "simulator/"),
    ("sim/", "core/"), ("sim/", "storage/"), ("sim/", "server/"), ("sim/", "simulator/"),
    ("app/", "sim/"), ("app/", "simulator/"),
    ("core/", "app/"), ("env/", "app/"), ("storage/", "app/"), ("server/", "app/"),
]

SOURCE_SUFFIXES = {".h", ".hpp", ".cc", ".cpp"}


HEX_DIGITS = set("0123456789abcdefABCDEF")


def is_digit_separator(text: str, i: int) -> bool:
    """True for the ' in a C++14 number such as 1'000'000 (not a char literal)."""
    return 0 < i < len(text) - 1 and text[i - 1] in HEX_DIGITS and text[i + 1] in HEX_DIGITS


def strip_comments_and_strings(text: str) -> str:
    """Blank out comments and string/char literals while keeping line numbers,
    so prose such as "never call std::thread" in a comment is not flagged.
    (Raw string literals are not handled; src/ does not use them.)"""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j == -1 else j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j == -1 else j + 2
        elif text[i] in "\"'" and not is_digit_separator(text, i):
            quote, j = text[i], i + 1
            while j < n and text[j] not in (quote, "\n"):
                j += 2 if text[j] == "\\" else 1
            if j < n and text[j] == quote:
                j += 1  # include the closing quote
        else:
            out.append(text[i])
            i += 1
            continue
        out.append(re.sub(r"[^\n]", " ", text[i:j]))
        i = j
    return "".join(out)


def is_production_impl(rel: pathlib.PurePosixPath) -> bool:
    return rel.parts[0] == "env" and rel.name.startswith("system_")


def check_file(path: pathlib.Path, rel: pathlib.PurePosixPath) -> list[str]:
    raw = path.read_text(encoding="utf-8")
    problems = []

    # Layering, on the raw text (include paths are string literals).
    for line_no, line in enumerate(raw.splitlines(), 1):
        m = re.match(r'\s*#\s*include\s*"([^"]+)"', line)
        if not m:
            continue
        for prefix, forbidden in LAYERING:
            if str(rel).startswith(prefix) and m.group(1).startswith(forbidden):
                problems.append(f"{rel}:{line_no}: src/{prefix} must not include {forbidden} headers"
                                f" (found \"{m.group(1)}\")")

    if is_production_impl(rel):
        return problems

    code = strip_comments_and_strings(raw)
    for line_no, line in enumerate(code.splitlines(), 1):
        for pattern, hint in BANNED:
            m = re.search(pattern, line)
            if m:
                problems.append(f"{rel}:{line_no}: '{m.group(0).strip()}' is banned here: {hint}")
    return problems


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    src = pathlib.Path(argv[1]).resolve()
    if not src.is_dir():
        print(f"not a directory: {src}", file=sys.stderr)
        return 2

    files = sorted(p for p in src.rglob("*") if p.suffix in SOURCE_SUFFIXES)
    problems = []
    for path in files:
        rel = pathlib.PurePosixPath(path.relative_to(src).as_posix())
        problems.extend(check_file(path, rel))

    for p in problems:
        print(p)
    if problems:
        print(f"\ndeterminism lint: {len(problems)} violation(s) in {src}")
        print("Real-world access belongs only in src/env/system_* (DESIGN.md section 7.1).")
        return 1
    print(f"determinism lint: {len(files)} files clean")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
