#!/usr/bin/env python3
"""Chooses the next port of `session.sh ports`, and shows its results.

  ports.py next <file>.ports     the next port's number; nothing when it is enough
  ports.py show <file>.ports

A start is slow when its p50 is SLOW times the median of the first round's."""
import statistics
import sys

SLOW = 1.12
FIRST_ROUND = 50  # at most
WANTED = 3        # slow ones, before they are tried again
REPEATS = 4


def read(path):
    """Each start: its port's number, its p50, and the rows of ports.c: time, port, answers, fastest, median."""
    starts = []
    for line in open(path, encoding="utf-8"):
        if line.startswith("== "):
            _, port, p50 = line.split()
            starts.append((int(port), float(p50), []))
        elif len(words := line.split()) == 5 and words[1].isdigit():
            starts[-1][2].append([float(word) for word in words])
    return starts


def plan(starts):
    """The first round, its slow ports, and the order of the second round, which is empty while the first goes on."""
    first = []
    for number, (port, p50, _) in enumerate(starts[:FIRST_ROUND]):
        if port != number:  # a port of before: the second round
            break
        first.append(p50)
    usual = statistics.median(first) if first else 0
    slow = [port for port, p50 in enumerate(first) if p50 > SLOW * usual]
    if len(first) < FIRST_ROUND and (len(first) < 8 or len(slow) < WANTED):
        return first, slow, []
    slow = sorted(slow, key=lambda port: -first[port])[:WANTED]
    others = sorted((port for port, p50 in enumerate(first) if p50 <= SLOW * usual),
                    key=lambda port: abs(first[port] - usual))[:WANTED]
    both = [port for pair in zip(slow, others) for port in pair]
    return first, slow, [port for turn in range(REPEATS) for port in (both if turn % 2 == 0 else both[::-1])]


def show(starts):
    first, slow, second = plan(starts)
    usual = statistics.median(first)
    print(f"first round: {len(first)} ports, median p50 {usual:.1f} us; slow: "
          + (", ".join(f"{port} ({first[port]:.1f})" for port in slow) or "none"))
    for port in dict.fromkeys(second):
        again = [p50 for number, p50, _ in starts[len(first):] if number == port]
        print(f"  port {port} ({'slow' if port in slow else 'usual'}, {first[port]:.1f}) again: "
              + " ".join(f"{p50:.1f}" for p50 in again))
    print("\nround trips of the other ports beside each start, in us: medians of the seconds, lowest, median and highest "
          "port")
    print("  start  port    p50   in the warm-up             under load")
    for number, (port, p50, rows) in enumerate(starts):
        times = sorted({row[0] for row in rows})
        text = ""
        for window in (times[1:7], times[-9:-1]):
            by_port = {}
            for time, other, answers, _, median in rows:
                if time in window and answers:
                    by_port.setdefault(other, []).append(median / 1000)
            medians = sorted(statistics.median(values) for values in by_port.values())
            text += (f"   {medians[0]:6.1f} {statistics.median(medians):6.1f} {medians[-1]:6.1f}" if medians
                     else "   no answers          ")
        print(f"  {number:5}  {port:4}  {p50:5.1f}{text}{'   slow' if p50 > SLOW * usual else ''}")


if __name__ == "__main__":
    what, file = sys.argv[1:]
    if what == "show":
        show(read(file))
    else:
        done = read(file)
        ahead = plan(done)
        if not ahead[2]:
            if len(ahead[0]) < FIRST_ROUND:
                print(len(ahead[0]))
        elif len(done) - len(ahead[0]) < len(ahead[2]):
            print(ahead[2][len(done) - len(ahead[0])])
