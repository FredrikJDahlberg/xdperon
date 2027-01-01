# Adaptive's Aeron benchmark, over AF_XDP

Adaptive, who make Aeron, published round trips on AWS for open-source Aeron over UDP and for Aeron Premium over DPDK:
[Aeron on AWS: 2025 Performance Benchmark Results](https://aws.amazon.com/blogs/industries/aeron-on-aws-2025-performance-benchmark-results).
This is their benchmark, [aeron-io/benchmarks](https://github.com/aeron-io/benchmarks), run on the same instance type over
UDP and over AF_XDP with xdperon. Aeron Premium needs a license and was not run, so every DPDK figure here is theirs.

## Results

Round trips in µs, p50 / p99 / p99.9. Ours are medians of three runs of 60 s, or one run with busy polling. No message
was lost.

| | 100K a second | 1M a second |
| --- | --- | --- |
| Java driver, UDP | 30.0 / 58.5 / 102.7 | 56.3 / 130.1 / 170.1 |
| C driver, UDP | 30.4 / 59.1 / 112.1 | 58.6 / 128.3 / 162.2 |
| Java driver, UDP with busy polling, one run | 24.7 / 49.0 / 70.4 | 43.1 / 86.9 / 184.8 |
| C driver, UDP with busy polling, one run | 23.4 / 45.2 / 61.4 | 44.3 / 90.5 / 178.0 |
| **C driver, AF_XDP with xdperon** | **21.2 / 30.3 / 33.7** | **31.4 / 44.7 / 51.6**, and one slow run in three; 1 start in 72 later, below |
| *Adaptive:* Java driver, UDP | 21 / 32 / 46 | 30 / 57 / 206 |
| *Adaptive:* C driver, UDP | 22 / 43 / 60 | 35 / 84 / 413 |
| *Adaptive:* Aeron Premium, DPDK | 24 / 29 / 31 | 30 / 39 / 43 |

- **With busy polling, the C driver over UDP comes within 7 % of Adaptive's at 100K.** So the hosts and the setup are
  probably close to theirs there, and they may have had busy polling on. At 1M it is 27 % slower at p50 and 8 % at p99.
  The Java driver stays further behind.
- **AF_XDP gains most at the high percentiles.** Against UDP with busy polling, p50 is 9 % lower at 100K and 29 % at 1M,
  p99 33 % and 51 %, and p99.9 45 % and 71 %.
- **AF_XDP against their DPDK:** at 100K 12 % faster at p50, 4 % slower at p99 and 9 % at p99.9. At 1M, by the medians,
  5 %, 15 % and 20 % slower. See below for how little a few µs say.

The ranges of the three runs:

| | p50 | p99 | p99.9 |
| --- | --- | --- | --- |
| 100K, Java, UDP | 30.0–30.8 | 57.6–64.0 | 100.4–119.1 |
| 100K, C, UDP | 30.3–33.3 | 58.9–62.0 | 103.7–114.8 |
| 100K, AF_XDP | 20.8–22.6 | 29.4–30.3 | 33.6–34.9 |
| 1M, Java, UDP | 56.3–57.1 | 129.2–130.4 | 164.5–174.3 |
| 1M, C, UDP | 58.4–96.4 | 126.2–165.9 | 157.2–203.1 |
| 1M, AF_XDP | 31.0–**88.2** | 44.4–**122.2** | 51.0–**136.2** |

### What to expect from one start to the next

Latency at 1M a second differs between starts of Aeron, over UDP as well as over AF_XDP, and between pairs of hosts.
That does not come from xdperon: UDP does not use it, and is affected more. In a later test, ordinary pings between the
hosts, outside Aeron, became slow at the same time as xdperon did, so it lies in the hosts or the network between them.
In the three sets of starts below, each on a pair of hosts of its own, p50 in µs:

| | C driver, UDP | C driver, AF_XDP with xdperon |
| --- | --- | --- |
| Starts | 71 | 72 |
| Usual p50, by pair | 60, 48 and 48 | **31, 25 and 25** |
| Starts of more than 1.5 times their pair's best | 5 of 71 | **1 of 72** |
| Starts that fell behind, with a p50 of 6 ms | 3 of 71 | **none** |
| Messages lost | none | none |

- **xdperon is the steadier of the two**, and its usual latency is about half of UDP's on every pair. In its one slow
  start it was as slow as UDP is in a slow one, 88 µs. Another four starts were at 31 to 32 µs where 25 was usual.
- **In the later test xdperon fell behind too**, in the last 2 of 23 starts on another pair, with a p50 of 131 and
  50 ms. The pings were slow then as well.
- **A start mostly keeps its level**, good or bad, for as long as was measured: up to 60 s after 30 s of warm-up. Starting
  again may help, but it did not in the later test, where the next start was slow too.
- **Compare only what ran on the same hosts, in turns**, with many short starts rather than one long run.
- xdperon dropped nothing, neither for damage nor for want of room: on the echo host in all these starts, and on the
  client, whose counters were read from the second set on. It verifies the checksums of all that arrives.

**Where latency matters on EC2:**

- **Measure the latency after starting**, at the real load, and compare it with what is usual between those hosts.
- **Keep a light ping over ordinary UDP running beside the system**, between the same hosts, and note its usual level. If
  it slows down too, look at the hosts or the network. If it does not, look at Aeron and the application.
- **If both are slow, try other hosts** rather than only starting again. To see whether AWS's limits are at work, compare
  `ethtool -S <interface> | grep allowance_exceeded` from before and after, on both hosts.
- **Consider whole machines**, the largest size or `.metal`, or hardware of your own: on smaller sizes other customers
  may share the machine and its network card. Whether that prevents the slow periods was not tested.

The rest of this section is how this was found, and what has been ruled out as the cause.

### One slow run in three at 1M

The last AF_XDP run at 1M had 88.2 / 122.2 / 136.2 µs, where the other two had 31.0 to 31.4 at p50. One of the three
over UDP with the C driver was slow as well, with 96.4 at p50. The cause is not known.

**It was slow from beginning to end**, and not for a moment in between. From the same histograms, in µs:

| 1M, one run each | Fastest message | p10 | p50 | p90 | p99 |
| --- | --- | --- | --- | --- | --- |
| AF_XDP, first | 20.5 | 27.5 | 31.0 | 36.2 | 44.4 |
| AF_XDP, second | 20.4 | 27.5 | 31.4 | 37.2 | 44.7 |
| AF_XDP, last | 33.5 | 72.1 | 88.2 | 107.3 | 122.2 |
| UDP, C driver, first | 34.2 | 50.9 | 58.4 | 77.0 | 128.3 |
| UDP, C driver, slow | 36.6 | 77.4 | 96.4 | 124.5 | 165.9 |
| UDP, C driver, last | 36.8 | 51.2 | 58.6 | 76.8 | 126.2 |

More than 90 % of the slow run's messages over AF_XDP took longer than 99 % of those in the good ones, and not one was
as fast as their fastest. So whatever it was, it was there when the measuring began, after the warm-up.

- Its threads were on the right cores, and xdperon dropped nothing. The echo host sent 17.0 million datagrams
  instead of 21.0 million, and the client 28.2 million instead of 25.4 million, for as many messages. So the messages
  were bundled otherwise; what that says is under the next test.
- It was not stolen CPU time: the four cores in use lost 20 ms at most in the 36 minutes since the start. AWS's limits
  on bandwidth and packets were never exceeded, the card dropped nothing that was for AF_XDP, and the kernel logged no
  errors.
- Earlier tests could not have shown it. Aeron over AF_XDP had no slow run in 30 at 800k a second, but with 100-byte
  messages, and its runs at 1M and more were mostly of 3 s.

Three runs cannot tell how often it happens, hence the next test.

### Thirty starts of each at 1M

`ec2/session.sh starts` starts the same benchmark afresh 30 times over UDP and 30 over AF_XDP, taking turns, at 1M, with
10 s of warm-up and 10 s measured. It is a test of its own: Adaptive's benchmark stays as it is, and results of the two
are not to be mixed. Run on 1 January 2027 on a third pair of hosts, set up as the second and as close, 17.0 µs by
`xdperon-ping`. UDP was without busy polling. No message was lost.

| | C driver, UDP | C driver, AF_XDP |
| --- | --- | --- |
| Normal | 17 starts, p50 59 to 62 µs | **29 starts, p50 30 to 33 µs** |
| Slow | 10 starts, p50 77 to 95 µs | 1 start, p50 87.6 µs |
| Collapsed | 3 starts, p50 about 6,050 µs | none |

Medians in µs of the starts of each kind:

| | Fastest message | p10 | p50 | p90 | p99 |
| --- | --- | --- | --- | --- | --- |
| UDP, normal | 37.2 | 52.1 | 59.9 | 79.6 | 131.8 |
| UDP, slow | 41.8 | 68.6 | 87.3 | 118.1 | 162.1 |
| AF_XDP, normal | 20.9 | 27.5 | 31.0 | 36.3 | 42.8 |
| AF_XDP, slow | 29.7 | 74.5 | 87.6 | 104.0 | 119.9 |

The kinds are told apart by the gaps in p50, between 62 and 77 µs for UDP and between 33 and 88 for AF_XDP. The script's
own mark, 1.5 times the lowest, leaves out most of the slow ones over UDP.

- **The slow state is real, and not AF_XDP's alone.** It came back on other hosts, and over UDP in 13 starts of 30,
  counting the collapsed ones. So its cause is probably in what the two share: Aeron, the benchmark or the hosts.
- **Over AF_XDP it is much rarer**, 1 start in 30. That is too few to give a rate: anything up to about one in six fits.
  When it comes, AF_XDP is as slow as a slow start over UDP.
- **It shows in the datagrams.** At most four of these messages fit in one. Each host sent the same 10.25 million
  messages, but in the slow start over AF_XDP the echo host put 3.5 into each datagram, where it put 2.8 to 2.9 in the
  normal ones, and the client 2.1 instead of 2.2 to 2.3. The slow run above has the same: 3.5 instead of 2.9. So either
  a queue stood on the echo host, or messages came to it in bursts. The next tests speak for the second.
- **The collapse is probably a full window.** At 1M a second, 6 ms are some 6,000 messages or 2 MB, and the benchmark
  sets Aeron's window and socket buffers to 2 MB. That was not checked.
- Again no core in use lost more than 50 ms of CPU time, and no limit of AWS's was exceeded.

### Where the time goes, and three settings that were tried

On a fourth pair of hosts, 17.3 µs by `xdperon-ping`, on the same day. `starts` now samples the counters of both hosts
each second, and `ec2/samples.py` shows from them where messages wait. First the same 30 starts of each:

| p50 at 1M | C driver, UDP | C driver, AF_XDP |
| --- | --- | --- |
| Usual | 26 starts, 46 to 53 µs | **26 starts, 24.9 to 25.7 µs** |
| A step slower | 2 starts, 58.8 and 60.4 µs | 4 starts, 31.4 to 32.0 µs |
| Slow | 2 starts, 77.8 and 78.7 µs | none |

- **A start lands on a level and stays there.** The fastest message differs as well: 18 µs on the usual level over AF_XDP
  and 21 on the next. What was normal on the third pair, 20.9 and 31.0, is that slower level, so AF_XDP can do better
  than the 31.4 µs at the top of this page. Those are still the results of the benchmark as Adaptive run it.
- **No messages wait in Aeron**, on any level: neither to be sent nor to be read, on either host. So the time goes
  between the two drivers, in the kernel, the card or the network.
- **Java is not needed for it.** Of ten runs with `aeron-ping`, which is in C, at 800k on 30 December, nine had a p50 of
  23.8 to 24.9 µs and one 30.3.
- Each thread had its core to itself, and the hosts have one processor and one NUMA node.

Then the core that takes the card's interrupts, as the kernel's part of AF_XDP runs there and DPDK has none. It is core 1
and was not isolated. Each setting took turns with the present ones on the same hosts:

| p50 at 1M | UDP | AF_XDP |
| --- | --- | --- |
| As it is, 8 starts | 46.2 to 59.6, median 48.8 | 25.1 to 25.7, median 25.2 |
| That core never sleeps (`-awake`), 8 starts | 43.0 to 55.9, median 45.4 | 25.0 to 25.5 and one 31.2, median 25.2 |
| The same, and NAPI deferral (`-defer`), 8 starts | 48.4 to 50.7, median 49.4 | **Fails: about 300k a second instead of 1M** |
| As it is, 5 starts | 45.8 to 60.5, median 47.6 | 25.1 to 25.7, median 25.2 |
| Interrupts on an isolated core (`-irq`), 5 starts | 46.0 to 55.7, median 51.4 | 25.0 to 25.4, median 25.2 |

- **None of them makes AF_XDP faster.** The slower level came with the core kept awake too, so light sleep is not its
  cause. Other programs took nearly none of core 1's time, so isolating it had little to win.
- **Do not combine NAPI deferral with xdperon on this driver.** With `napi_defer_hard_irqs` 100 and `gro_flush_timeout`
  5000 all eight starts held only 300k a second, with a full window waiting to be sent on the client. Why was not looked
  into; core 1 did no network work then, so it may all have been on xdperon's own core.
- **Over UDP** keeping the core awake may save some 3 µs at the median, and deferral gave the most even starts. Eight
  starts are too few to say that either prevents slow ones.
- The test with `-irq` was stopped after 20 starts, so it can only show a large effect.

What decides the level is not known; the next test rules out page faults. As the usual level on one pair of hosts is the
slower one on another, for nearly all of 30 starts, the hosts, their cards or the network between them are the likeliest.
Other ports, for which another path may be taken, were tested [later](#pings-beside-it); bare metal was not.

It did not come back between two containers on a Mac, without zero-copy, in 20 starts over UDP at 1M and 10 over AF_XDP
at 500k.

### Page faults, and memory taken at the start

Adaptive's settings let Aeron's buffers get their memory as they are first used, in pages of 4 KB. On a fifth pair of
hosts, `starts` took turns with a second variant, `-touched`, in which they get all of it at the start:
`aeron.term.buffer.sparse.file=false` and `aeron.pre.touch.mapped.memory=true`. It was to have been 30 starts of each,
and was ended early, by choice:

| At 1M, p50 (lowest to highest) / median p99 | C driver, UDP | C driver, AF_XDP |
| --- | --- | --- |
| As Adaptive have it | 11 starts, 48.0 (45.9 to 60.1) / 128 | 12 starts, 25.1 (25.0 to 25.8) / 37.0 |
| Memory taken at the start | 11 starts, 45.8 (45.4 to 49.0) / 115 | 12 starts, 25.5 (25.3 to 26.1) / 37.5 |

- **Page faults do not explain a slow start.** They end in the warm-up: at full rate the drivers had at most three
  in the last 10 s, and the start of 60.1 µs had no more than the others. At most one page in a start came from a disk.
- **Over UDP, taking the memory at the start looks better**, by 2 µs at p50 and 13 µs at p99, and no start was slow. Eleven
  starts are too few to say that it prevents slow ones. Over AF_XDP it changes nothing that matters.

### Pings beside it

To see whether a slow start is slow for its ports only or for all traffic, `ec2/session.sh ports` gives each start of
Aeron over AF_XDP a source port of its own. Beside it, on a core of its own, `ec2/ports.c` sends pings from 20 other ports
over ordinary UDP, 2,000 a second in all. This was between two c6in.8xlarge, a smaller size than above, in one placement
group. The first 8 s or so of each start are warm-up at 25,000 messages a second, and then come 10 s at 1M:

| Starts | Aeron over AF_XDP at 1M, p50 | Pings during the warm-up, median | The fastest of them | Pings lost |
| --- | --- | --- | --- | --- |
| 1 to 19 | 25.3 to 26.3 µs | 24 µs | 20 µs | none |
| 20 and 21 | 29.0 and 29.3 µs | 27 µs | 21 µs | none |
| 22 and 23 | 131 and 50 ms | 44 and 45 µs | 38 µs | 12 and 13 %, at the full rate |

A lost ping is one without an answer within 2 ms.

- **All 20 ports became slow together**, and before the full load came. So it is not the path of one port, and neither
  xdperon nor Aeron, which the pings do not use. Whether it is the network, or the card or machine under one of the
  hosts, is not known. Another customer's load on shared hardware would fit, but was not shown.
- **Ports matter, but little.** Two of the 20 were some 6 to 10 % slower than the middle one, by the medians of the
  first 14 starts. In starts 20 and 21 these two rose by 10 µs, and the others by 2 to 3. That speaks for the network,
  where ports can take different paths; in the last two starts all were alike.
- **The port alone does not decide it.** Start 23 had the same port as start 21, with 50 ms instead of 29.3 µs.
- **Both changes came between two starts**, so that restarting the driver has a part in it cannot be excluded. But the
  level was about the same in the start after each change, so a restart did not end it.
- The cores of the driver and the benchmark kept their clock speed, 3.5 GHz. AWS's limits were not read in this test.
- It was to have repeated the slow ports and the usual ones, and ended early because of an error in the script, since
  corrected. So how long the slow period lasted is not known.

### An earlier pair of hosts

These hosts are the second pair. The first was given back, as `xdperon-ping` took 30.0 µs between them instead of 17.0.
It had one run of 5 s of each, with isolated cores and the same settings:

| | 100K a second | 1M a second |
| --- | --- | --- |
| Java driver, UDP | 40.6 / 89.0 / 128.1 | 58.7 / 166.0 / 213.6 |
| C driver, UDP | 40.5 / 77.6 / 130.3 | 59.6 / 154.1 / 197.0 |
| C driver, AF_XDP with xdperon | 32.7 / 42.1 / 47.4 | 37.4 / 51.4 / 58.6 |

So the results above are those of a well-placed pair, and another launch may give 10 µs more.

## What was run

| | |
| --- | --- |
| Hosts | Two c6in.16xlarge in a cluster placement group, eu-north-1a, 1 January 2027 |
| Processor | Intel Xeon Platinum 8375C, 32 cores, hyperthreading off |
| System | Ubuntu 22.04, kernel 6.8.0-1076-aws |
| Cores | 5 to 8 isolated (`isolcpus=managed_irq,domain` and `rcu_nocbs`): sender 5, receiver 6, conductor 7, client or echo 8 |
| Network | Amazon's `ena` driver 3.0.0 with zero-copy, MTU 1500, one queue, no interrupt delay (`rx-usecs` and `tx-usecs` 0) |
| Kernel settings | `rmem_max` and `wmem_max` 16 MB, `vm.swappiness` 0, irqbalance off |
| Aeron | C driver 1.54.4; Java driver and clients 1.54.0, which the benchmark brings; Java 17 |
| Benchmark | Commit `53577e1`, its `remote-echo-benchmarks` unmodified, with its own driver settings |
| Load | 288-byte messages, one at a time, 100K and 1M a second, Aeron MTU 1408 |
| Runs | 30 s of warm-up and 60 s measured, the benchmark's defaults; three of each, taking turns |

The configurations:

- `harness-java` and `harness-udp`: Aeron's Java and C drivers over UDP, as Adaptive's script starts them.
- `harness-xdp`: the C driver with xdperon. `ec2/harness-aeronmd` takes the place of `aeronmd`, and loads the transport.
- `harness-java-read` and `harness-udp-read`: the two over UDP again, with `net.core.busy_read=50`, one run
  of each, after the others.

The percentiles are the first steps of the benchmark's histogram at or above them: 99.06 for p99 and 99.902 for p99.9.
`ec2/session.sh harness` runs all this but the extra, with the benchmark's own run lengths unless told otherwise.

## How it differs from Adaptive's

Their post leaves much out, and refers to a guide that one has to ask for, which was not used here. So some of these are
differences, and others are only unknown.

| | Adaptive | Here | What it may do |
| --- | --- | --- | --- |
| Kernel network settings | "Networking buffers" and "TCP settings", not listed | Buffers only | **Perhaps the most, for UDP.** Amazon's [guide to the driver](https://github.com/amzn/amzn-drivers/blob/master/kernel/linux/ena/ENA_Linux_Best_Practices.rst) advises busy polling for low latency. Whether they had it on is not known. Here it took 7 µs off p50 at 100K and 14 µs at 1M, for the C driver |
| Distance between the hosts | Not stated, nor any ping | 17.0 µs by `xdperon-ping` | Some 10 µs at 100K, as the earlier pair shows |
| Message size | Not stated; 288 bytes in their older tests | 288 bytes | Little at 100K, more at 1M |
| Run length and number | Not stated | The script's default length, three runs | The highest percentiles |
| Aeron's version | Not stated; the benchmark used 1.48.6 to 1.50.0 from October 2025 to January 2026 | 1.54 | Not known |
| The benchmark's version | Not stated | December 2026 | In November 2026 its warm-up was changed so that the sending loop is compiled before it measures. That may lower the highest percentiles here |
| Network driver | Not stated | 3.0.0, of December 2026 | Not known. The kernel's own has no zero-copy |
| Queues, interrupt delay | Not stated | One queue, no delay | Several µs for UDP, either way |
| Isolated cores | Yes; which ones and how is not stated | Yes | The highest percentiles |
| Deep sleep of idle cores | Not stated | Left on | Nothing measurable: turned off on the first pair, UDP and AF_XDP stayed as they were |
| Threads of the driver | Two for the network | Two over UDP, one over AF_XDP | xdperon wants the sender and receiver on one |
| Region | Not stated | eu-north-1 | Not known |

**What can be compared:** UDP and AF_XDP here, as they took turns on the same hosts. Against Adaptive's DPDK, a
difference of a few µs says nothing, as the distance between the hosts alone can make that.

## How old theirs is

- The post is of **12 February 2026**. A drawing in it was uploaded on 31 January, and its title says 2025.
- So the tests were run before February 2026, **at least 11 months** before these, and probably late in 2025. The post
  does not give their date. In the benchmark's history, a commit of 18 October 2025 is called "Latest benchmarks using
  Aeron 1.48.6", which may be them.
- The post before it, with much slower results, is of November 2023 and used c5n.9xlarge and c6i.32xlarge.

## Whether the instances have changed since

**The type is the same.** AWS brought out c6in in November 2022, with third-generation Intel Xeon processors and its
Nitro v4 network cards, and still describes it so.

**Whether AWS has changed what is beneath it is not known.** AWS can update the cards' firmware, the hypervisor and the
network without saying so, and an instance does not show their versions. No announcement of a change to c6in's latency
was found. What was found:

- Since May 2025 the queues of a network card can be [shared out between its
  interfaces](https://aws.amazon.com/about-aws/whats-new/2025/05/aws-ec2-instances-ena-queue-allocation-network-interfaces).
  That was before their tests, and is not used here.
- The latest gains in latency that AWS has announced are of EFA, another kind of interface, on other instances.

Running their UDP setup again is the nearest to a check. At 100K the C driver came within 7 % of theirs, with busy
polling, so there is no sign of a large change. It cannot rule one out, as the settings above may differ.
