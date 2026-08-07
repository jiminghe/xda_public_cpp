#!/usr/bin/env python3
"""Check a config_measure_cycling_test log for failed cycles.

The cycling test writes one line per cycle with the packets it received, plus a
FAIL line for every step that did not work and a summary at the end. This script
re-derives the result from the per-cycle lines instead of trusting the summary,
and shows how much the packet count varied between cycles.

Usage:
    python3 scripts/analyze_cycle_log.py log_260807_001543.txt

Exits 0 when every cycle ran without failures, 1 otherwise.
"""

import argparse
import os
import re
import sys

CYCLE_RE = re.compile(r"cycle (\d+): (\d+) packets in ([\d.]+) s \(([\d.]+) Hz\)")
HEADER_RE = re.compile(r"--- cycle (\d+)/(\d+) ---")
PROBLEM_MARKERS = ("FAIL", "ERROR", "WARNING", "CONFIRMED")


def analyze(path):
    cycles = []        # (number, packets, seconds, hz)
    started = 0
    total = None
    problems = []
    state_changes = 0

    with open(path, "r", errors="replace") as f:
        for line_no, line in enumerate(f, 1):
            line = line.rstrip("\n")

            m = HEADER_RE.search(line)
            if m:
                started += 1
                total = int(m.group(2))
                continue

            m = CYCLE_RE.search(line)
            if m:
                cycles.append((int(m.group(1)), int(m.group(2)),
                               float(m.group(3)), float(m.group(4))))
                continue

            if "Device state:" in line:
                state_changes += 1
                continue

            if any(marker in line for marker in PROBLEM_MARKERS):
                problems.append((line_no, line))

    return cycles, started, total, problems, state_changes


def report(path, cycles, started, total, problems, state_changes):
    print("=" * 72)
    print("log file            : %s (%.1f kB)" % (path, os.path.getsize(path) / 1e3))
    print("cycles started      : %d%s" % (started, " of %d" % total if total else ""))
    print("cycles completed    : %d" % len(cycles))
    print("mode switches logged: %d (expect 2 per completed cycle)" % state_changes)

    if cycles:
        packets = [c[1] for c in cycles]
        rates = [c[3] for c in cycles]
        durations = [c[2] for c in cycles]
        print("packets per cycle   : min %d, max %d, mean %.1f"
              % (min(packets), max(packets), sum(packets) / len(packets)))
        print("rate per cycle      : min %.2f Hz, max %.2f Hz, mean %.2f Hz"
              % (min(rates), max(rates), sum(rates) / len(rates)))
        print("measured stretch    : min %.2f s, max %.2f s" % (min(durations), max(durations)))
        print("total packets       : %d" % sum(packets))

        # A cycle that received far fewer packets than its neighbours is the
        # interesting case even when the program did not call it a failure.
        median = sorted(packets)[len(packets) // 2]
        weak = [c for c in cycles if c[1] < median * 0.95]
        if weak:
            print("-" * 72)
            print("cycles below 95%% of the median (%d packets):" % median)
            for number, count, seconds, hz in weak:
                print("  cycle %-4d %d packets in %.2f s (%.2f Hz)" % (number, count, seconds, hz))

    print("-" * 72)
    if problems:
        print("PROBLEMS            : %d lines" % len(problems))
        for line_no, text in problems[:50]:
            print("  line %-8d %s" % (line_no, text))
        if len(problems) > 50:
            print("  ... %d more" % (len(problems) - 50))
    else:
        print("PROBLEMS            : none - no FAIL, ERROR, WARNING or CONFIRMED lines")

    missing = (total - len(cycles)) if total else 0
    print("=" * 72)
    clean = not problems and missing == 0 and len(cycles) == started
    if clean:
        print("VERDICT             : all %d cycles completed without failures" % len(cycles))
    else:
        print("VERDICT             : problems found, see above")
    return clean


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("log", help="log file written by config_measure_cycling_test")
    args = p.parse_args()

    if not os.path.exists(args.log):
        print("no such file: %s" % args.log, file=sys.stderr)
        return 2

    cycles, started, total, problems, state_changes = analyze(args.log)
    return 0 if report(args.log, cycles, started, total, problems, state_changes) else 1


if __name__ == "__main__":
    sys.exit(main())
