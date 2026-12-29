# xdperon

AF_XDP for low-latency UDP on Linux, in two parts:

- `xdperon-ping` measures how much AF_XDP saves: the round-trip latency of UDP datagrams between two hosts, over an
  ordinary kernel socket or over AF_XDP, with the same code around both.
- `libxdperon_aeron.so` is an AF_XDP transport for Aeron's C media driver. At 100k messages a second a round
  trip took 19 µs at p50, against 24 for the best UDP: see [With Aeron](#with-aeron).

Both use eBPF: a small program, `bpf/xdperon.bpf.c`, is loaded onto the network interface at its XDP hook, where it sees
each packet before the kernel's network stack does. It passes datagrams for xdperon's own addresses and ports to an
AF_XDP socket and leaves all other traffic to the kernel. Everything else is ordinary C in user space.

## Results

Round trips in µs between two c6in.8xlarge in one placement group, 29 December 2026, 100-byte messages, one queue, kernel
7.0.0-1021-aws. **Compare only within a table**: the two were different hosts and drivers. No message was lost but where
the text says so.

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

**With Ubuntu's driver**, which has no zero-copy, at 100k msg/s. Medians of five 10 s runs, or three for the last UDP row.

| Transport | p50 | p99 | p99.9 |
| --- | --- | --- | --- |
| UDP, the host's default settings | 81 | 121 | 133 |
| UDP, no interrupt delay | 36 | 57 | 73 |
| UDP, no interrupt delay, `--busy-poll 50` | 25 | 42 | 58 |
| UDP, no interrupt delay, `net.core.busy_read=50` | 24 | 36 | 55 |
| AF_XDP in copy mode, no interrupt delay | 32 | 72 | 88 |
| AF_XDP in copy mode, no interrupt delay, `--busy-poll 50` | 39 | 72 | 83 |

## Building and testing

`make check` works from any host with docker. It builds in an Ubuntu 24.04 container and runs every mix of transports
between two network namespaces. The latencies it prints are of a virtual link and say nothing about a real network.

On a Linux host:

```sh
sudo apt-get install clang gcc make libbpf-dev libxdp-dev linux-libc-dev
make                      # build/xdperon-ping
```

It needs root, for loading the XDP program, and Linux 5.11 or later for `--busy-poll` with AF_XDP.

## Using it

```sh
sudo build/xdperon-ping pong --interface ens5 --transport xdp
sudo build/xdperon-ping ping --interface ens5 --transport xdp --peer 10.0.0.12 --rate 100000
```

- **`--rate N`** is open loop: each ping is timed from when it was due, so a stall counts against every ping due during
  it. Without it the next ping goes out when the reply is in.
- **`--busy-poll USEC`** has the polling thread run the driver's receive processing instead of waiting for interrupts.
- **`--copy off`** refuses to run without zero-copy. The first line printed says which mode was bound.
- `build/xdperon-ping --help` lists the rest.

The two sides are independent, so `udp` on one and `xdp` on the other works too.

Datagrams for other ports, and all other traffic, pass through to the kernel. The XDP program goes away with the process,
even when it is killed. It does not replace an XDP program that is already on the interface.

## With Aeron

`build/libxdperon_aeron.so` is the same AF_XDP code as a transport for Aeron's C media driver. The driver loads it by
name and needs no change; clients, channels and the protocol stay as they are, and a driver on UDP at the other end
does not notice. It is tried with Aeron 1.54.4, between network namespaces and between two EC2 hosts.

Round trips in µs between two Aeron clients on two more such hosts as in [Results](#results), 29 December 2026: 100-byte
messages, Amazon's `ena` driver 3.0.0 with zero-copy, no interrupt delay, one queue, driver threads that never sleep. The UDP
column is the best of four setups: with and without `net.core.busy_read=50`, with the sender and receiver on one thread
and on two. Medians of five 6 s runs, or two 3 s runs from 400k.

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

`AERON="1.54.4 <commit>" ec2/session.sh up` builds Aeron on the hosts too, and `ec2/session.sh aeron` runs this.

```sh
make aeron AERON=../aeron   # a source tree of the driver's own release: its structures are compiled in

sudo env AERON_DRIVER_DYNAMIC_LIBRARIES=$PWD/build/libxdperon_aeron.so \
    AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport \
    AERON_THREADING_MODE=SHARED_NETWORK XDPERON_INTERFACE=ens5 aeronmd
```

| Variable | Meaning |
| --- | --- |
| `XDPERON_INTERFACE` | Required: the interface to use |
| `XDPERON_QUEUE` | The interface's queue, 0 unless set |
| `XDPERON_COPY` | `auto`, `on`, or `off` to insist on zero-copy |
| `XDPERON_BUSY_POLL_US`, `XDPERON_GENERIC_XDP=1` | As the options of `xdperon-ping` |
| `XDPERON_REPORT=1` | Prints on closing what AF_XDP and the kernel each carried |

- **Every channel also has its UDP socket.** It reserves the port, and carries what AF_XDP does not: other interfaces,
  loopback, multicast, IPv6, datagrams larger than the MTU, and channels that ask for media timestamps.
- **Peers' MAC addresses are learned from what they send.** The first datagrams to a peer go through the kernel, which
  resolves the address, and so do those to a peer not heard for two seconds. This also covers gateways and a peer that
  moves to another host.
- **The sender and receiver must share a thread**, as they share one AF_XDP socket. The threading mode `DEDICATED` is
  refused.
- **A channel's socket is looked at every few milliseconds**, as each look is a system call, and on every pass while it
  has something to give. So the first datagram that comes that way may wait: one from this host to its own address, or
  one that arrives on another queue than the socket's, as below.
- `AERON_SOCKET_SO_RCVBUF` still limits the receiver window, though AF_XDP does not use that buffer. The socket options
  for the type of service have no effect on what AF_XDP sends.

`sudo test/aeron.sh <aeron's binaries> build/libxdperon_aeron.so` runs Aeron's own samples between two drivers. It
needs their CMake build, and about 1 GB in `/dev/shm`.

`sudo test/cluster.sh <aeron's binaries> build/libxdperon_aeron.so <seqeron> <flat|routed> xdp` runs a three-member
[seqeron](https://github.com/FredrikJDahlberg/seqeron) cluster, an Aeron Cluster, on simulated hosts in one subnet or
three. It drops 1 % of the packets, kills the leader's driver and cuts the leader off, and a producer must still see
every message once, in order. It needs Java 21, a seqeron checkout that has `sequencer.externalDriver`, with its uber jar
built, and up to 5 GB in `/dev/shm`.

## On EC2

`ec2/session.sh` does all of this section: `plan` checks the account and creates nothing, `up` launches two instances in a
network of their own, `run` makes the comparison and prints a summary, and `down` removes everything. The instances
terminate themselves after 45 minutes; the free network and key around them stay until `down`. Its header lists the
settings. By hand:

Attaching an XDP program, and the settings below, can interrupt the interface for a moment, and ssh with it. A second
interface for the test avoids that; give it a subnet of its own, or Linux may send its datagrams through the first.

1. **MTU.** Amazon's driver documentation gives 3,502 bytes as the most for an XDP program like this one, and EC2's
   default is 9,001: `sudo ip link set ens6 mtu 1500`.
2. **One queue.** An AF_XDP socket receives from one queue. Either give the interface a single one,
   `sudo ethtool -L ens6 combined 1`, or steer the port with `ethtool -N`, which ENA supports from Nitro v5 on. When
   datagrams arrive on another queue, the counters printed at the end name it.
3. **Zero-copy.** Amazon's own ENA driver has it, re-enabled in 2.13.0. The one in Ubuntu's 7.0.0-1021-aws
   kernel does not. `ethtool -i ens6` shows the version, and `--copy off` tells for certain. `up` builds and loads
   Amazon's when `ENA_DRIVER` names a release and its commit. Loading it brings the MTU back to 9,001.
4. **UDP buffers.** `sudo sysctl net.core.rmem_max=2097152`, or the program says that its buffer was capped.
5. **Cores.** Run each side under `taskset`, away from the cores that take the interface's interrupts.

Attaching an XDP program makes ENA forget its interrupt settings, so set them again once both sides have started.

Then, at 20k, 100k and 400k messages a second, five interleaved runs of each on one launch:

| Run | Transport | Interrupt moderation | What it shows |
| --- | --- | --- | --- |
| A | udp | as it comes | The baseline |
| B | udp | `ethtool -C ens6 adaptive-rx off rx-usecs 0 tx-usecs 0` | What tuning alone gives |
| C | udp, `--busy-poll 50` | as B | |
| D | xdp | as B | |
| E | xdp, `--busy-poll 50` | as B | What AF_XDP adds |

Compare the best of D and E with the best of B and C, not with A. Read the original settings with `ethtool -c ens6`
first, to put them back.

## Limits

For `xdperon-ping`: IPv4 without options, one queue, one peer on the same subnet (or `--peer-mac` with the gateway's
address), and payloads of 24 to 1,458 bytes. Received checksums are not verified.

Not tested: network cards other than ENA, and more than three hosts on a real network.

## License

Apache License 2.0, see `LICENSE`. The eBPF program, `bpf/xdperon.bpf.c`, is under the BSD 2-Clause License
(`bpf/LICENSE-BSD`) or version 2 of the GPL instead, at your choice, as it tells the kernel.
