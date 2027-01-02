# Measurements

All that was measured, for the results in the [readme](../README.md#results). The figures of 29 December 2026 are from
before xdperon verified the checksums of what it receives. [30 December](#aeron-with-checksums-verified) compares the
two: it costs nothing that could be measured.

## `xdperon-ping`

Round trips in µs between two c6in.8xlarge in one placement group, 29 December 2026, 100-byte messages, one queue,
kernel 7.0.0-1021-aws. **Compare only within a table**: the two were different hosts and drivers. No message was lost
but where the text says so.

**With zero-copy**: Amazon's `ena` driver 3.0.0, no interrupt delay. Medians of five 10 s runs.

| Transport | p50 at 20k msg/s | p99 | p99.9 | p50 at 100k msg/s | p99 | p99.9 |
| --- | --- | --- | --- | --- | --- | --- |
| UDP | 40 | 47 | 53 | 39 | 56 | 67 |
| UDP, `--busy-poll 50` | 31 | 42 | 48 | 30 | 45 | 56 |
| UDP, `net.core.busy_read=50` | 29 | 36 | 42 | 29 | 44 | 55 |
| **AF_XDP, zero-copy** | **26** | **35** | **43** | **26** | **38** | **47** |
| AF_XDP, zero-copy, `--busy-poll 50` | 32 | 40 | 47 | 34 | 48 | 57 |
| AF_XDP, copy mode | 37 | 46 | 54 | 35 | 50 | 60 |

Do not add `--busy-poll` to zero-copy with this driver. It asks to be woken after every pass, so the program's own loop
already runs it, and the kernel's polling is extra work.

**The highest rate held**, one thread on each host sending and receiving. Two or three runs of 3 to 5 s a step:

| Transport | Held | p50 there, µs | Fell behind at |
| --- | --- | --- | --- |
| UDP, `net.core.busy_read=50` | 300k msg/s | 40–45 | 400k |
| UDP | 400k msg/s | 66 | 500k |
| AF_XDP, zero-copy | 600k msg/s | 54 | 800k |
| AF_XDP, copy mode | 600k msg/s | 70 | 800k in one run of two, with 396 messages lost |

Zero-copy does all its work on the program's core. Copy mode and UDP without polling leave part of it to the core that
takes the interrupts, so they use more than one.

**With Ubuntu's driver**, which has no zero-copy, at 100k msg/s. Medians of five 10 s runs, or three for the last UDP
row.

| Transport | p50 | p99 | p99.9 |
| --- | --- | --- | --- |
| UDP, the host's default settings | 81 | 121 | 133 |
| UDP, no interrupt delay | 36 | 57 | 73 |
| UDP, no interrupt delay, `--busy-poll 50` | 25 | 42 | 58 |
| UDP, no interrupt delay, `net.core.busy_read=50` | 24 | 36 | 55 |
| AF_XDP in copy mode, no interrupt delay | 32 | 72 | 88 |
| AF_XDP in copy mode, no interrupt delay, `--busy-poll 50` | 39 | 72 | 83 |

## Aeron

Round trips in µs between two Aeron clients on two more such hosts, 29 December 2026: 100-byte messages, Amazon's `ena`
driver 3.0.0 with zero-copy, no interrupt delay, one queue, driver threads that never sleep. The UDP column is the best
of four setups: with and without `net.core.busy_read=50`, with the sender and receiver on one thread and on two. Medians
of five 6 s runs, or two 3 s runs from 400k.

| Messages a second | UDP p50 | p99 | p99.9 | AF_XDP p50 | p99 | p99.9 |
| --- | --- | --- | --- | --- | --- | --- |
| 20k | 24 | 34 | 38 | **20** | 30 | 32 |
| 100k | 24 | 33 | 37 | **19** | 29 | 33 |
| 400k | 29 | 42 | 48 | **22** | 32 | 37 |
| 800k | 48 | 106 | 139 | **24** | 36 | 42 |
| 1.2M | thousands | | | **24** | 37 | 44 |
| 2M | thousands | | | **27** | 43 | 50 |
| 3.2M | not run | | | **34** | 54 | 62 |
| 4M | not run | | | **42** | 69 | 83–441 |

- **AF_XDP held 4M messages a second each way and fell behind at 5M**, with one thread for the network on each host
  and no datagram lost up to 4M. The client itself, one thread, may be part of that limit.
- **UDP held 800k in its best setups, and none held 1.2M.** Its socket buffer overflowed when it was as large as the
  receiver window, 2 MB: small datagrams take several times their length. With 16 MB, which the UDP figures from 800k
  are with, nearly nothing changed: a queue of 5 to 12 ms stood instead.
- One stream one way, as fast as it goes: 6.0M messages a second, against 5.1M for the best UDP. Medians of three.

## Aeron, with checksums verified

30 December 2026, two c6in.8xlarge in one placement group in eu-north-1a: kernel 7.0.0-1021-aws, Amazon's `ena` driver
3.0.0 with zero-copy, no interrupt delay, one queue, 100-byte messages, the driver's sender and receiver on one thread.
*Before* is xdperon at `11854b0`; *now* is `efbbe62`, which verifies checksums and has the counters. UDP is without
`net.core.busy_read`, so not at its best: that had 24 µs where this has 31.5, on other hosts. Compare only within this
section.

**Round trips at 100k messages a second**, in µs, and one stream one way as fast as it goes. Medians of 15 rounds of
10 s, the three taking turns and in reverse order every second round, with the range. No message was lost.

| | p50 | p99 | p99.9 | One stream, messages a second |
| --- | --- | --- | --- | --- |
| UDP | 31.5 (31.3–33.6) | 46.6 (44.3–80.7) | 113.9 (60.5–179.1) | 5.32M (5.26–5.38) |
| AF_XDP, before | 19.0 (18.7–20.0) | 30.4 (28.2–33.4) | 77.4 (43.6–114.2) | 5.99M (5.97–5.99) |
| AF_XDP, now | 18.9 (18.7–19.6) | 28.9 (26.7–35.7) | 64.1 (35.3–113.0) | 5.98M (5.97–6.00) |

**The highest rate held**, each way. The rate rose in steps of 100k from 4M, or of 40k from 800k for UDP, 3 s each,
until Aeron fell behind: a message not sent or lost, or a p99 of 1 ms or more. Three climbs each, taking turns.

| | Held | p50 / p99 there, µs |
| --- | --- | --- |
| UDP | 1.0M, 1.0M, 0.96M | 82 / 211 at 0.96M |
| AF_XDP, before | 4.8M, 4.7M, 4.7M | 70 / 162 at 4.7M |
| AF_XDP, now | 5.4M, 5.4M, 5.4M | 86 / 204 |

UDP may hold a little more at its best, with `net.core.busy_read` and two threads: on 29 December that did better than
this setup at 800k, and fell behind at 1.2M.

Why xdperon now holds more than before is not known: it does more for each datagram. On the way there, medians of the
three climbs, p50 / p99 in µs:

| Messages a second | Before | Now |
| --- | --- | --- |
| 4.0M | 43 / 82 | 37 / 56 |
| 4.4M | 48 / 74 | 40 / 86 |
| 4.7M | 70 / 162 | 43 / 76 |
| 5.0M | | 50 / 94 |
| 5.2M | | 60 / 93 |
| 5.4M | | 86 / 204 |
| 5.5M | | fell behind |

**Contents.** Before that, every byte of 44 million messages was compared, sent both ways: 20 million of up to 100 bytes
and 2 million of up to 5,000 each way, and 20,000 over 100 channels opened one after another. All were right and in
order. By the counters each host received every datagram that the other sent, 5.9 million each way. All but one went by
AF_XDP, and none was damaged, dropped or on another queue.

`ec2/session.sh aeron`, `limit` and `contents` made these.

## Aeron, receiving on two queues

30 December 2026, two other c6in.8xlarge in eu-north-1a, set up as in the section above. *Before* is `main` at one
queue, the others are `f7dd99c`, which receives on all the queues that the interface has. Round trips in µs, medians of
ten runs with the range of p50. No message was lost.

| | 100k a second: p50 | p99 | p99.9 | 800k a second: p50 | p99 | p99.9 |
| --- | --- | --- | --- | --- | --- | --- |
| Before | 19.3 (19.2–20.2) | 32.6 | 63 | 24.1 (24.0–26.4) | 43.0 | 196 |
| Now, one queue | 19.4 (19.2–19.9) | 30.3 | 62 | 24.3 (23.8–30.3) | 44.0 | 227 |
| Now, two queues | 21.0 (20.3–21.7) | 32.6 | 68 | 25.4 (23.9–25.6) | 42.6 | 155 |

**The second queue costs latency when messages arrive on it**, not by being there. At 800k, p50 was 23.9–24.1 in the
four runs where the busier direction arrived on queue 0, and 25.4–25.6 in the six where it arrived on queue 1. Moving
queue 1's interrupt to another core, or to queue 0's, did not change that.

The probable reason is that xdperon sends on queue 0 only. In ENA's driver, the system call that sends on a queue also
does the receiving work of that queue, at once and on the sending thread; another queue waits for its interrupt.
Sending on queue 1 as well as receiving there was as fast as queue 0 in two of four runs, but 38 µs in the others, so
this is not settled.

**Listening on one queue of two is far worse** when messages arrive on the other, as the kernel then delivers them: at
800k, p50 was from 44 µs to 12 ms in the runs that this happened in.

During the session everything became 7 to 8 µs slower, `main` too, for a reason not found: compare the runs that looked
into the cause only with each other.

**Contents.** Every byte was compared over one queue and over two. All were right, by AF_XDP with zero-copy on both
queues, and none was damaged or dropped.

**Queues.** With an XDP program and zero-copy, this driver started with 8, 9 and all 16 queues.

## Aeron, after the changes of 30 December

31 December 2026, two other c6in.8xlarge in eu-north-1a, set up as in the two sections above, with one queue. *Before*
is `b77ce57` and *now* is `1db074a`. Between them, xdperon came to take back every send buffer that is done with, to
send a burst by AF_XDP whole or not at all, and to count what the interface drops and which channels are left to the
kernel.

**Round trips at 100k messages a second**, in µs, and one stream one way as fast as it goes. Medians of 15 rounds of
10 s with the range, taking turns as before. No message was lost.

| | p50 | p99 | p99.9 | One stream, messages a second |
| --- | --- | --- | --- | --- |
| UDP | 33.4 (33.1–34.6) | 87.1 (73.2–122.7) | 193.8 (167.4–235.0) | 4.94M (4.91–4.98) |
| AF_XDP, before | 19.2 (19.1–19.9) | 48.2 (33.1–64.4) | 111.8 (74.9–178.9) | 5.97M (5.96–5.99) |
| AF_XDP, now | 19.1 (19.1–19.7) | 47.4 (33.0–59.1) | 113.2 (90.0–131.5) | 5.98M (5.97–5.99) |

At this rate the changes cost nothing that could be measured. This has one channel each way, so it does not show what
they are for: before, send buffers ran short when more than 16 channels sent at once.

**The highest rate held**, each way, in steps of 100k from 4M. Three climbs each, taking turns, with before always
first. A step was 10 s here and 3 s in the section on checksums, so do not compare the two.

| | Held | p50 / p99 there, µs |
| --- | --- | --- |
| AF_XDP, before | 5.1M, 5.0M, 5.1M | 55 / 337 at 5.0M |
| AF_XDP, now | 5.0M, 5.0M, 5.0M | 65 / 468 |

**It is now a little slower close to its limit.** Up to 4.5M the two were alike. From 4.6M, p50 was higher in nearly
every climb: by 4 µs at 4.6M and 10 µs at 5.0M, by the medians. The cause was not looked for.

**The count of what the interface drops works with zero-copy.** In one step, at 4.1M, xdperon counted 12 packets, and
the network card's own count of overruns was 12 as well. Aeron sent again what was missing. Neither count rose at
any other time, not even where Aeron fell behind: its flow control holds the sender back first. Nor did `xdperon-ping`
overflow the card when asked for 3M a second, as its one thread for both ways then sends late.

**Contents.** Every byte of 44 million messages was compared first, as on 30 December. All were right and in order, all
but one datagram went by AF_XDP, and none was damaged or dropped.

## Aeron, after the changes of 2 January

2 January 2027, two other c6in.8xlarge in eu-north-1a, set up as in the sections above, with one queue. *Before* is
`cd9d8aa` and *now* is `0a229db`. Between them, xdperon came to respect a smaller MTU on the way, to tell its state, to
open AF_XDP again when it was lost, to take every port, and to send Aeron's type of service.

**Round trips at 100k messages a second**, in µs, and one stream one way as fast as it goes. Medians of 15 rounds of
10 s with the range, taking turns as before. No message was lost.

| | p50 | p99 | p99.9 | One stream, messages a second |
| --- | --- | --- | --- | --- |
| UDP | 33.5 (33.1–35.8) | 99.0 (70.3–129.9) | 196.9 (155.6–248.8) | 4.92M (4.89–4.98) |
| AF_XDP, before | 19.1 (18.9–19.8) | 47.0 (30.3–57.4) | 103.4 (58.9–121.5) | 5.98M (5.96–5.99) |
| AF_XDP, now | 19.3 (19.0–19.9) | 40.9 (29.4–77.2) | 93.1 (65.9–159.7) | 5.97M (5.94–5.99) |

The p50 was 0.2 µs higher, and higher in 10 of the 15 rounds. The p99 and p99.9 differ by less than they do from one
round to the next.

**The highest rate held**, each way, in steps of 100k and 10 s. Six climbs each, taking turns: before went first in
three, and now in the others. A rate was held when everything came back with a p99 below 1 ms. The 5.4M of
30 December was with steps of 3 s, which are easier to hold, so do not compare the two.

| | Held | p50 / p99 at 4.9M, µs | At 5.0M |
| --- | --- | --- | --- |
| AF_XDP, before | 5.0M in all six | 57 / 292 | 66 / 426 |
| AF_XDP, now | 5.0M, 4.9M, 4.8M, 4.9M, 5.0M, 4.9M | 59 / 321 | 69 / 1,333, in the five climbs that came so far |

**It is now a little slower close to its limit**, by about 2 % of the rate. From 4.6M to 5.0M, p50 was 1 to 3 µs higher
by the medians. The order made no difference. The cause was not looked for.

**Coming back.** The XDP program was taken off six times under a stream of messages of up to 1,000 bytes, three times on
either host. It was back after 199 to 327 ms, with zero-copy and the same interrupt settings, and every byte of the
159 million messages was right. The driver looks once a second, so it can take a second longer than that. Each time, the
interface was interrupted: pings through the kernel, one every 10 ms, went unanswered for 12 to 44 ms at the longest.
This is what the driver does by itself since these changes; before, AF_XDP stayed lost until it was restarted. An
interface that is replaced was only tried on virtual links.

**Contents.** Every byte of 44 million messages was compared first, as on 30 December. All were right and in order, all
but one datagram went by AF_XDP, and none was damaged or dropped.

## A cluster

A three-member [seqeron](https://github.com/FredrikJDahlberg/seqeron) cluster on Aeron's C driver, a c6in.8xlarge for
each member in one placement group, 29 December 2026: 100-byte messages from a client on the leader's host, Amazon's
`ena` driver 3.0.0, no interrupt delay. Over UDP the driver had three threads and 16 queues, with
`net.core.busy_read=50`; over AF_XDP two threads and one queue, with zero-copy. Latency runs from when a message was due
to be sent until the client had it back, committed by the cluster. p50 / p99 in µs:

| Messages a second | UDP | AF_XDP | |
| --- | --- | --- | --- |
| 100k | 30 / 44 | 27 / 38 | Medians of three 15 s runs |
| 400k | 37 / 50 | 30 / 43 | The same |
| 466k | 42 / 55 | 32 / 46 | From here in a second session, medians of five 10 s runs |
| 728k | 47 / 61 | 34 / 48 | |
| 909k | 56 / 72 | 37 / 52 | |
| 1.14M | 76 / 98 | 44 / 65 | |
| 1.42M | fell behind | fell behind | |

**The highest rate in smaller steps**, 30 December 2026, on other hosts in us-east-1, with checksums verified: steps of
5 % from 1.08M, five ramps of each in turn, 10 s a step. Medians of p50 / p99 in µs:

| Messages a second | UDP | AF_XDP |
| --- | --- | --- |
| 1.08M | 68 / 94 | 51 / 68 |
| 1.13M | 70 / 95 | 52 / 72 |
| 1.19M | 74 / 98 | 54 / 83 |
| 1.25M | 77 / 105 | 57 / 84 |
| 1.31M | fell behind in all five | 76 / 147 |
| 1.38M | | held in two of five |

Over AF_XDP that was the limit of the benchmark's client, not of the cluster: it fell behind its schedule with hardly a
send refused.

**With a faster client**, 31 December 2026, on other hosts in us-east-1. xdperon was the same as on 30 December,
`d8e02b5`. seqeron's client had become faster, and the two clients took turns. The steps were the same, then of 10 %
from 1.52M. The highest rate held, climb by climb:

| | Old client | Faster client |
| --- | --- | --- |
| UDP | 1.19M, 1.25M, 1.25M, 1.25M, 0.47M | 1.31M, 1.31M, 1.31M, 1.19M, and one that failed at its first step, 0.47M |
| AF_XDP | 1.25M, 1.31M, 1.31M | 2.02M, 2.23M, 2.45M |

Medians of p50 / p99 in µs with the faster client:

| Messages a second | UDP | AF_XDP |
| --- | --- | --- |
| 1.08M | 62 / 225 | 42 / 57 |
| 1.25M | 69 / 84 | 44 / 59 |
| 1.31M | 70 / 85 | 44 / 60 |
| 1.38M | fell behind | 45 / 60 |
| 1.67M | | 49 / 65 |
| 2.02M | | 53 / 70 |
| 2.23M | | 56 / 3,217, held in two of three |

- AF_XDP held 54 to 86 % more than UDP did at best.
- Over UDP the limit is probably the driver's sender thread. At 1.38M the leader sent about 460,000 packets a second,
  with next to no retransmissions. The thread's CPU time was not measured.
- What limits the cluster over AF_XDP now is not known. It is less than half of what Aeron alone holds, so the network
  is probably not the limit.
- Three climbs over UDP ended early, all with the same member as the leader. That member also led the best climb over
  AF_XDP, so the reason is open.
- This was one launch, with one client. No message was lost.

In the second session of 29 December the AF_XDP runs came after the others, on the same hosts. seqeron's own document of
this, `doc/records/plans/network-settings.md`, also has its Java driver.

## In Azure

On 1 January 2027, to see whether xdperon works on other network cards. Two virtual machines with two virtual cores
each, Ubuntu 24.04, Linux 7.0.0-1027-azure, Accelerated Networking, and an MTU of 1,500. One run of each, so these show
what works and not how fast it is. Two cores are also too few to give Aeron's driver, the application and the card's
interrupts a core each, as in the runs on EC2. xdperon was attached to the card's interface and took its address from
`eth0`.

### Mellanox ConnectX-4 Lx

Standard_D2s_v4 in East US; driver `mlx5_core`, firmware 14.30. The two were not placed close together, and the 0.8 ms
of a round trip hides any difference between the transports. 100 bytes at 20,000 a second, unless said otherwise;
latencies in µs:

| Run | p50 | p99 | p99.9 | Lost |
| --- | --- | --- | --- | --- |
| UDP, before the others | 900 | 3,715 | 4,061 | 0 of 140,000 |
| UDP, after them | 817 | 856 | 872 | 0 of 140,000 |
| Zero-copy | 819 | 855 | 872 | 0 of 140,000 |
| Zero-copy, 24 bytes | 814 | 848 | 867 | 0 of 80,000 |
| Zero-copy, 1,458 bytes | 825 | 863 | 879 | 0 of 80,000 |
| Zero-copy, busy polling | 813 | 841 | 865 | 0 of 80,000 |
| Copying | 807 | 845 | 864 | 0 of 140,000 |
| Generic XDP | 810 | 843 | 862 | 0 of 80,000 |
| UDP, 200,000 a second | 1,017 | 7,057 | 9,364 | 0 of 800,000 |
| Zero-copy, 200,000 a second | 836 | 881 | 901 | 0 of 800,000 |

Generic XDP at first sent and received nothing: the kernel had been left to choose, and chose zero-copy. It now always
copies, and the run shown is with that.

Aeron 1.54.4 over zero-copy: 10,000 round trips of its own ping, 20,000 messages of which every byte was compared, and a
stream of 600,000 messages of 1,344 bytes, which all arrived. The stream ran at 42,000 messages a second, and at 41,000
over UDP. AF_XDP carried all but some 200 of the stream's and the comparison's 650,000 datagrams, and the card
dropped none.

### Microsoft MANA

Standard_D2s_v5 in Sweden Central, in one proximity placement group; driver `mana`. Binding with zero-copy was refused:
`Operation not supported`. 100 bytes at 20,000 a second:

| Run | p50 | p99 | p99.9 | Lost |
| --- | --- | --- | --- | --- |
| UDP, first | 67 | 77 | 88 | 0 of 240,000 |
| UDP, last | 89 | 47,514 | 55,050 | 4,750 of 140,000 |
| Copying | 56 | 62 | 71 | 4,545 of 140,000 |
| Generic XDP | 64 | 71 | 88 | 0 of 140,000 |

The interfaces' own counters of dropped packets account for all that copying lost; why they were dropped is not known.
113,361 sends were refused as well, and tried again. Attached to `eth0` instead of the card,
the pings arrived and no reply was sent.

## The comparison

To repeat the first part, on hosts set up as the readme says under [On EC2](../README.md#on-ec2):

At 20k, 100k and 400k messages a second, five interleaved runs of each on one launch:

| Run | Transport | Interrupt moderation | What it shows |
| --- | --- | --- | --- |
| A | udp | as it comes | The baseline |
| B | udp | `ethtool -C ens6 adaptive-rx off rx-usecs 0 tx-usecs 0` | What tuning alone gives |
| C | udp, `--busy-poll 50` | as B | |
| D | xdp | as B | |
| E | xdp, `--busy-poll 50` | as B | What AF_XDP adds |

Compare the best of D and E with the best of B and C, not with A. Read the original settings with `ethtool -c ens6`
first, to put them back.
