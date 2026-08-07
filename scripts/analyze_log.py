#!/usr/bin/env python3
"""Check an mti_example log for data loss and communication problems.

The interesting question for a long recording is whether sampletimefine - the
device's own 10 kHz sample clock - advances by exactly one sample period per
packet. Any larger step means packets never reached the host; any step of zero
or backwards means duplicated or reordered data. Everything else in here (host
clock drift, status word, the events the program logged) is context for the
gaps that are found.

Usage:
    python3 scripts/analyze_log.py log_260807_014300.txt
    python3 scripts/analyze_log.py log.txt --max-gaps 50 --gaps-csv gaps.csv

Exits 0 when the recording is continuous and free of logged errors, 1 otherwise.
"""

import argparse
import os
import sys

# sampletimefine counts 100 us ticks and wraps at 2^32.
TICKS_PER_SECOND = 10000
STF_WRAP = 1 << 32

# Column positions in the CSV rows written by mti_example.
COL_HOST_TIME = 0
COL_STF = 1
COL_STATUS = 14
COLUMN_COUNT = 15


class Gap:
    """A discontinuity in the device sample clock."""

    def __init__(self, line_no, host_time, prev_stf, stf, expected_step):
        self.line_no = line_no
        self.host_time = host_time
        self.prev_stf = prev_stf
        self.stf = stf
        self.step = (stf - prev_stf) % STF_WRAP
        # A step of one sample period is normal; anything beyond that is missing data.
        self.missing = self.step // expected_step - 1 if expected_step else 0
        self.seconds = self.step / TICKS_PER_SECOND

    def backwards(self):
        return self.step == 0 or self.step > STF_WRAP // 2


class Analysis:
    def __init__(self):
        self.rows = 0
        self.malformed = 0
        self.events = []          # (line_no, text) for the program's own log lines
        self.gaps = []
        self.first_stf = None
        self.last_stf = None
        self.first_host = None
        self.last_host = None
        self.status_counts = {}
        self.step_counts = {}     # sample clock step -> occurrences
        self.host_step_min = None
        self.host_step_max = None
        self.host_step_sum = 0.0
        self.host_steps = 0


def is_event_line(line):
    """The program's own output: '[12.345s] ...' or plain text lines."""
    return not line[:1].isdigit()


def parse(path, expected_rate):
    """Single pass over the log; keeps only aggregates, not the samples."""
    a = Analysis()
    expected_step = None
    prev_stf = None
    prev_host = None

    with open(path, "r", errors="replace") as f:
        for line_no, line in enumerate(f, 1):
            line = line.rstrip("\n")
            if not line:
                continue

            if is_event_line(line):
                # Skip the CSV header and the banner lines printed before streaming.
                if line.startswith("["):
                    a.events.append((line_no, line))
                continue

            fields = line.split(",")
            if len(fields) != COLUMN_COUNT:
                a.malformed += 1
                continue

            try:
                host = float(fields[COL_HOST_TIME])
                stf = int(fields[COL_STF])
            except ValueError:
                a.malformed += 1
                continue

            status = fields[COL_STATUS]
            a.status_counts[status] = a.status_counts.get(status, 0) + 1

            a.rows += 1
            if a.first_stf is None:
                a.first_stf = stf
                a.first_host = host
            a.last_stf = stf
            a.last_host = host

            if prev_stf is not None:
                step = (stf - prev_stf) % STF_WRAP
                a.step_counts[step] = a.step_counts.get(step, 0) + 1

                if expected_step is None:
                    # Derived from the requested rate, or from the first step seen.
                    expected_step = (TICKS_PER_SECOND // expected_rate) if expected_rate else step

                if step != expected_step:
                    a.gaps.append(Gap(line_no, host, prev_stf, stf, expected_step))

            if prev_host is not None:
                dt = host - prev_host
                a.host_step_sum += dt
                a.host_steps += 1
                if a.host_step_min is None or dt < a.host_step_min:
                    a.host_step_min = dt
                if a.host_step_max is None or dt > a.host_step_max:
                    a.host_step_max = dt

            prev_stf = stf
            prev_host = host

    a.expected_step = expected_step
    return a


def dominant_step(a):
    """The sample clock step that occurs most often, i.e. the actual period."""
    if not a.step_counts:
        return None
    return max(a.step_counts.items(), key=lambda kv: kv[1])[0]


def report(a, path, max_gaps, gaps_csv):
    print("=" * 72)
    print("log file            : %s (%.1f MB)" % (path, os.path.getsize(path) / 1e6))
    print("data rows           : %d" % a.rows)
    if a.malformed:
        print("malformed rows      : %d" % a.malformed)

    if a.rows < 2:
        print("Not enough data to analyse.")
        return False

    step = dominant_step(a)
    rate = TICKS_PER_SECOND / step if step else 0
    stf_span = (a.last_stf - a.first_stf) % STF_WRAP
    host_span = a.last_host - a.first_host
    expected_rows = stf_span // step + 1 if step else 0

    print("host time span      : %.1f s (%.2f h)" % (host_span, host_span / 3600.0))
    print("device clock span   : %.1f s" % (stf_span / TICKS_PER_SECOND))
    print("sample period       : %d ticks (%.1f Hz)" % (step, rate))
    print("expected rows       : %d" % expected_rows)
    print("missing samples     : %d (%.4f %%)"
          % (expected_rows - a.rows,
             100.0 * (expected_rows - a.rows) / expected_rows if expected_rows else 0.0))

    # Host clock against the device clock: a steady offset is normal, a large one
    # points at the host, not at the link.
    if stf_span:
        drift_ppm = (host_span - stf_span / TICKS_PER_SECOND) / (stf_span / TICKS_PER_SECOND) * 1e6
        print("host vs device clock: %+.1f ppm over the whole recording" % drift_ppm)

    print("host inter-arrival  : min %.4f s, mean %.4f s, max %.4f s"
          % (a.host_step_min, a.host_step_sum / a.host_steps, a.host_step_max))

    print("status word         : " + ", ".join(
        "%s x%d" % (k if k else "<empty>", v) for k, v in sorted(a.status_counts.items())))

    print("-" * 72)
    if not a.gaps:
        print("SAMPLE CLOCK        : continuous, no packets lost")
    else:
        lost = sum(g.missing for g in a.gaps if not g.backwards())
        back = [g for g in a.gaps if g.backwards()]
        print("SAMPLE CLOCK        : %d discontinuities, %d samples lost" % (len(a.gaps), lost))
        if back:
            print("                      %d of them go backwards or repeat a timestamp" % len(back))
        print()
        print("%-12s %-12s %-12s %-12s %s" % ("host_time", "prev_stf", "stf", "gap_s", "lost"))
        for g in a.gaps[:max_gaps]:
            print("%-12.4f %-12d %-12d %-12.4f %s"
                  % (g.host_time, g.prev_stf, g.stf, g.seconds,
                     "backwards" if g.backwards() else g.missing))
        if len(a.gaps) > max_gaps:
            print("... %d more (use --max-gaps to see them)" % (len(a.gaps) - max_gaps))

    if gaps_csv:
        with open(gaps_csv, "w") as f:
            f.write("line,host_time,prev_stf,stf,gap_seconds,lost_samples\n")
            for g in a.gaps:
                f.write("%d,%.4f,%d,%d,%.4f,%d\n"
                        % (g.line_no, g.host_time, g.prev_stf, g.stf, g.seconds, g.missing))
        print("\ngap table written to %s" % gaps_csv)

    print("-" * 72)
    problems = [e for e in a.events
                if "WARNING" in e[1] or "ERROR" in e[1] or "CONFIRMED" in e[1]]
    if not a.events:
        print("EVENTS              : none logged")
    else:
        print("EVENTS              : %d logged, %d of them warnings or errors"
              % (len(a.events), len(problems)))
        for line_no, text in a.events[:max_gaps]:
            print("  line %-9d %s" % (line_no, text))
        if len(a.events) > max_gaps:
            print("  ... %d more" % (len(a.events) - max_gaps))

    print("=" * 72)
    clean = not a.gaps and not problems and not a.malformed
    print("VERDICT             : " + ("continuous recording, no problems found"
                                      if clean else "problems found, see above"))
    return clean


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("log", help="log file written by mti_example")
    p.add_argument("--rate", type=int, default=0,
                   help="expected output rate in Hz (default: derive from the data)")
    p.add_argument("--max-gaps", type=int, default=25,
                   help="how many gaps and events to print (default 25)")
    p.add_argument("--gaps-csv", default=None,
                   help="also write every gap to this CSV file")
    args = p.parse_args()

    if not os.path.exists(args.log):
        print("no such file: %s" % args.log, file=sys.stderr)
        return 2

    a = parse(args.log, args.rate)
    return 0 if report(a, args.log, args.max_gaps, args.gaps_csv) else 1


if __name__ == "__main__":
    sys.exit(main())
