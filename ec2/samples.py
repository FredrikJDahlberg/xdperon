#!/usr/bin/env python3
"""Shows which host falls behind in the runs of `session.sh starts`, from the samples of both hosts' counters.

For each run, by its p50, and for each host: how many messages went into a datagram, and how many messages were waiting
at each stage, as medians of the samples taken at full rate. The stages are, in the order that a message passes them:
  send     written by the application, not yet sent by the driver (also what is behind the conductor's last look)
  read     received by the driver, not yet read by the application
Then how busy the core with the interface's interrupt was: with receiving for the kernel, and with other programs.
Last, how many pages a second the driver and the application used for the first time.
A message of 288 bytes takes 320 in Aeron's log, and four of them fill a datagram."""
import re
import statistics
import sys

MESSAGE = 320


def runs_of(path):
    """The p50 of each run, in order."""
    runs = []
    for line in open(path, encoding="utf-8", errors="replace"):
        if line.startswith("== "):
            runs.append([line.split()[1:3], None])
        elif runs and runs[-1][1] is None and (match := re.match(r" *([\d.]+) (0\.\d+|1\.0+) +\d+", line)):
            if float(match[2]) >= 0.5:
                runs[-1][1] = float(match[1])
    return runs


def samples_of(path):
    """For each run, the samples of each host: the time, and the sum of the counters of each kind."""
    runs = []
    for line in open(path, encoding="utf-8", errors="replace"):
        if line.startswith("== "):
            runs.append({"client": [], "echo": []})
        elif line.startswith("-- "):
            host = runs[-1][line.split()[1]]
        elif line.startswith("sample "):
            host.append({"time": float(line.split()[1])})
        elif line.startswith("interface "):
            host[-1]["tx"], host[-1]["rx"] = map(int, line.split()[1:])
        elif line.startswith("interrupt "):
            _, core, _, user, nice, system, idle, wait, hard, soft, *_ = line.split()
            host[-1]["core"], host[-1]["other"] = int(core), int(user) + int(nice) + int(system)
            host[-1]["network"], host[-1]["idle"] = int(hard) + int(soft), int(idle) + int(wait)
        elif line.startswith("faults "):
            counts = [int(count) if count.isdigit() else None for count in line.split()[1:]]
            for who, minor, major in (("driver", *counts[:2]), ("application", *counts[2:])):
                if minor is not None:
                    host[-1][f"{who} faults"] = minor + major
        elif match := re.match(r" *\d+: +(-?[\d,.]+) - (.*)", line):
            value = int(re.sub(r"[,.]", "", match[1]))
            name = match[2] if not re.match(r"(pub|snd|sub|rcv)-", match[2]) else re.split(r"[ :]", match[2])[0]
            host[-1][name] = host[-1].get(name, 0) + value
    return runs


def measures(samples):
    """Medians over the seconds at full rate, or None when there are none."""
    seconds = []
    for before, after in zip(samples, samples[1:]):
        took = after["time"] - before["time"]
        if took > 0 and "snd-pos" in before and "snd-pos" in after:
            seconds.append(((after["snd-pos"] - before["snd-pos"]) / MESSAGE / took, before, after, took))
    if not seconds or max(second[0] for second in seconds) <= 0:
        return None
    full = [second for second in seconds if second[0] > 0.8 * max(other[0] for other in seconds)]
    rows = []
    for rate, before, after, took in full:
        def grew(name):
            return after.get(name, 0) - before.get(name, 0)
        sent = grew("xdperon: datagrams sent by AF_XDP") or grew("tx")
        rows.append((rate, rate * took / sent if sent > 0 else 0,
            (after.get("pub-pos", 0) - after["snd-pos"]) / MESSAGE,
            (after.get("rcv-hwm", 0) - after.get("sub-pos", 0)) / MESSAGE,
            grew("Sender flow control limits, i.e. back-pressure events") / took,
            100 * grew("network") / max(1, grew("network") + grew("other") + grew("idle")),
            100 * grew("other") / max(1, grew("network") + grew("other") + grew("idle")),
            after.get("core", -1),
            *(grew(f"{who} faults") / took if f"{who} faults" in before and f"{who} faults" in after else -1
              for who in ("driver", "application"))))
    return [statistics.median(column) for column in zip(*rows)], len(rows)


def main():
    path = sys.argv[1]
    runs, samples = runs_of(path), samples_of(path + ".samples")
    if len(runs) != len(samples):
        sys.exit(f"{len(runs)} runs, but samples of {len(samples)}")
    print("\nboth hosts at full rate, run by run, the fastest first")
    print(f"{'rate':>8}  {'configuration':<20}{'p50':>8}  {'host':<7}{'messages/s':>11}{'a datagram':>11}"
          f"{'to send':>9}{'to read':>9}{'limited/s':>10}{'seconds':>8}{'core':>6}{'network':>9}{'other':>7}"
          f"{'driver faults/s':>17}{'application':>13}")
    for ((config, rate), p50), hosts in sorted(zip(runs, samples), key=lambda run: (run[0][0], run[0][1] or 0)):
        for host, its in hosts.items():
            found = measures(its)
            start = f"{rate:>8}  {config:<20}{p50 or 0:>8.1f}  {host:<7}"
            if found is None:
                print(f"{start}  no samples at full rate")
                continue
            (each, bundled, send, read, limited, network, other, core, *faults), count = found
            print(f"{start}{each:>11,.0f}{bundled:>11.2f}{send:>9.1f}{read:>9.1f}{limited:>10.1f}{count:>8}"
                  + (f"{core:>6.0f}{network:>8.1f}%{other:>6.1f}%" if core >= 0 else "")
                  + (f"{faults[0]:>17,.1f}{faults[1]:>13,.1f}" if min(faults) >= 0 else ""))


main()
