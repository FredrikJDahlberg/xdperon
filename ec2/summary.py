#!/usr/bin/env python3
"""Sums up a results file of session.sh: for each rate and configuration, the median of the runs and their range."""
import re
import statistics
import sys

runs = {}
key = None
lost = {}
streams = {}
for line in open(sys.argv[1], encoding="utf-8"):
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
    elif key and (match := re.search(r"expected to send ([\d,]+) .* only ([\d,]+)|expected ([\d,]+) vs received ([\d,]+)", line)):
        wanted, got = (int(value.replace(",", "")) for value in match.groups() if value)
        lost[key] = lost.get(key, 0) + wanted - got
    elif key and line.startswith("latency us:"):
        runs.setdefault(key, []).append([float(value) for value in re.findall(r"(?:p[\d.]+|max) ([\d.]+)", line)])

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
