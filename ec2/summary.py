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
