#!/usr/bin/env python3
"""Sums up a results file of session.sh: for each rate and configuration, the median of the runs and their range.

With --each, lists the runs of Adaptive's benchmarks one by one, and marks as slow those with a p50 of more than 1.5
times the lowest."""
import re
import statistics
import sys

each = sys.argv[1] == "--each"
spread = {}
runs = {}
key = None
lost = {}
streams = {}
for line in open(sys.argv[-1], encoding="utf-8"):
    if line.startswith("== "):
        _, config, rate = line.split()
        key = (int(rate) if rate.isdigit() else rate, config)
    elif key and (match := re.match(r"Total: .*?([\d.e+]+) msgs/sec", line)):
        streams.setdefault(key[1], []).append(float(match[1]))
    elif key and (match := re.match(r"ping: sent (\d+)(?: of \d+)?, lost (\d+)", line)):
        lost[key] = lost.get(key, 0) + int(match[2])
    elif key and line.startswith("Histogram ["):  # of Adaptive's benchmarks
        histogram = []
    elif key and (match := re.match(r" *([\d.]+) (0\.\d+|1\.0+) +\d+", line)):
        histogram.append((float(match[2]), float(match[1])))
    elif key and line.startswith("#[Max "):
        # The first of its steps at or above each percentile: 99.06 for p99, 99.902 for p99.9.
        runs.setdefault(key, []).append([next(v for q, v in histogram if q >= p) for p in (0.5, 0.99, 0.999)])
        spread.setdefault(key, []).append([next(v for q, v in histogram if q >= p) for p in (0, 0.1, 0.5, 0.9, 0.99)])
    elif key and (match := re.search(r"expected to send ([\d,]+) .* only ([\d,]+)|expected ([\d,]+) vs received ([\d,]+)", line)):
        wanted, got = (int(value.replace(",", "")) for value in match.groups() if value)
        lost[key] = lost.get(key, 0) + wanted - got
    elif key and line.startswith("latency us:"):
        runs.setdefault(key, []).append([float(value) for value in re.findall(r"(?:p[\d.]+|max) ([\d.]+)", line)])

if each:
    print("\nround trip in us, run by run")
    print(f"{'rate':>8}  {'configuration':<22}{'run':>4}{'fastest':>9}{'p10':>8}{'p50':>8}{'p90':>8}{'p99':>8}")
    for (rate, config), values in spread.items():
        slow = [value[2] > 1.5 * min(other[2] for other in values) for value in values]
        for number, value in enumerate(values):
            cells = f"{value[0]:>9.1f}" + "".join(f"{v:>8.1f}" for v in value[1:])
            print(f"{rate:>8}  {config:<22}{number + 1:>4}{cells}{'  slow' if slow[number] else ''}")
        print(f"{rate:>8}  {config:<22}{sum(slow)} of {len(values)} slow")
    sys.exit()

print("round trip in us, median of the runs (lowest-highest)")
print(f"{'rate':>8}  {'configuration':<22}{'p50':>22}{'p99':>22}{'p99.9':>24}  runs  lost")
for (rate, config), values in runs.items():
    cells = []
    for column in list(zip(*values))[:3]:
        cells.append(f"{statistics.median(column):.1f} ({min(column):.1f}-{max(column):.1f})")
    print(f"{rate:>8}  {config:<22}{cells[0]:>22}{cells[1]:>22}{cells[2]:>24}{len(values):>6}{lost.get((rate, config), 0):>6}")

if streams:
    print("\none stream, messages a second, median (lowest-highest)")
for config, rates in streams.items():
    print(f"{config:<22}{statistics.median(rates):>12,.0f} ({min(rates):,.0f}-{max(rates):,.0f})  runs {len(rates)}")
