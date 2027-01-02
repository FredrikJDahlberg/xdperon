<img src="doc/branding/xdperon-logo.svg" alt="xdperon, AF_XDP for low-latency UDP" width="480">

xdperon sends and receives UDP datagrams on Linux with less delay than an ordinary socket. It uses AF_XDP, which passes
them between a program and the network card without most of the kernel's network stack. A small
[eBPF program](#how-it-uses-ebpf) picks out the datagrams that are for xdperon; all other traffic goes to the kernel as
before.

It has two parts:

- **A transport for [Aeron](https://github.com/aeron-io/aeron)'s C media driver**, `libxdperon_aeron.so`. The driver
  loads it by name, and neither the driver nor Aeron's clients need changing. At 100k messages a second a round trip
  between two hosts took 19 µs at p50, against 24 µs for UDP at its best settings. See [With Aeron](#with-aeron).
- **A C library**, `libxdperon.a`, with the AF_XDP code itself. The transport is built on it, and other programs can be
  too. See [In another program](#in-another-program).

A tool comes with them: `xdperon-ping` measures round trips between two hosts over an ordinary socket or over AF_XDP, to
show what AF_XDP saves on your own network. See [Measuring with xdperon-ping](#measuring-with-xdperon-ping).

## Results

Measured on EC2 on 29 December 2026, between c6in.8xlarge in one placement group, with 100-byte messages, Amazon's `ena`
driver 3.0.0 with zero-copy, and no interrupt delay. UDP is at its best settings, with busy polling where that helped.
Latencies are p50 / p99 in µs. No message was lost at a rate shown. How it was measured, and everything else that was
tried, is in [`doc/measurements.md`](doc/measurements.md). xdperon did not verify the checksums of what it received
then, as it does now; a comparison on 30 December found no cost. The latest version was
[compared with the one before](doc/measurements.md#aeron-after-the-changes-of-2-january) on 2 January 2027: at 100k
messages a second its p50 was 0.2 µs higher, and the highest rate that it held was about 2 % lower.

**Aeron**, a round trip between two clients on two hosts:

| Messages a second | UDP | AF_XDP |
| --- | --- | --- |
| 20k | 24 / 34 | **20 / 30** |
| 100k | 24 / 33 | **19 / 29** |
| 400k | 29 / 42 | **22 / 32** |
| 800k | 48 / 106 | **24 / 36** |
| Highest rate held | 800k to 1.2M | **4.8M to 5.0M**, on 2 January |

**A three-member Aeron Cluster**, [seqeron](https://github.com/FredrikJDahlberg/seqeron), from when a message was due to
be sent until the client on the leader's host had it back, replicated:

| Messages a second | UDP | AF_XDP |
| --- | --- | --- |
| 100k | 30 / 44 | **27 / 38** |
| 466k | 42 / 55 | **32 / 46** |
| 909k | 56 / 72 | **37 / 52** |
| 1.14M | 76 / 98 | **44 / 65** |
| Highest rate held, on 31 December | 1.31M | **2.02M to 2.45M** |

The latencies are from an earlier session, with a slower client than the highest rates. Two of the five climbs over UDP
ended lower.

**Adaptive's own Aeron benchmark**, over UDP and over AF_XDP with xdperon, is in
[`doc/adaptive-benchmark.md`](doc/adaptive-benchmark.md), beside the figures that they published for Aeron Premium over
DPDK. It also says how much latency differs from one start to the next.

## Network cards

Zero-copy is what makes xdperon fast, and it depends on the card's driver. Without it, xdperon copies the packets, which
is slower, and by default it starts all the same. **Where latency matters, set `XDPERON_COPY=off`**, or `--copy off` for
`xdperon-ping`: then it does not start without zero-copy.

| Card | Driver | Zero-copy | Tried with |
| --- | --- | --- | --- |
| Amazon ENA | `ena`, [Amazon's own](#on-ec2) | Yes | Aeron, a cluster and `xdperon-ping`, at high rates |
| Mellanox ConnectX-4 Lx, in Azure | `mlx5_core` | Yes | Aeron and `xdperon-ping`: that it works, not how fast |
| Microsoft MANA, in Azure | `mana` | No | `xdperon-ping`: copying lost 3 % of the packets, for a reason not known |

The [runs in Azure](doc/measurements.md#in-azure) were short, on 1 January 2027, with Linux 7.0, between very small
virtual machines with two virtual cores each, so they say nothing about speed.

**In Azure** the card needs Accelerated Networking, and shows as an interface of its own beside `eth0`, which has the
address. Give both: `--interface enP7239s1 --address-interface eth0`, or `XDPERON_INTERFACE` and
`XDPERON_ADDRESS_INTERFACE`. `ip link show master eth0` names the card's. Which card a virtual machine gets is
Azure's choice, and can change when it is stopped and started again.

## How it uses eBPF

The eBPF program is `core/bpf/xdperon.bpf.c`. It is built into the binaries, and loaded and attached to the interface's
XDP hook with libbpf when they start. There it runs for each packet that arrives, before the kernel's network stack:

1. A packet that is not a whole IPv4 UDP datagram without IP options, or is longer than 3,840 bytes, goes on to the
   kernel.
2. So does one whose destination address and port are not in the map `endpoints`.
3. The rest are counted and redirected to the AF_XDP socket of the queue they arrived on, or go on to the kernel when
   that queue has none. The payload is in memory that the process shares with the interface: with zero-copy the network
   card writes it there itself.

| Map | Type | Holds | Written by |
| --- | --- | --- | --- |
| `endpoints` | hash | The addresses and ports to redirect | The process, as ports are opened and closed |
| `sockets` | XSKMAP | The AF_XDP socket of each queue | The process, once at the start |
| `arrivals` | per-CPU array | Those datagrams by queue, for the report at the end | The eBPF program |
| `strays` | per-CPU array | How many of them went on to the kernel, as their queue has no socket | The eBPF program |

eBPF is only on the receiving side: what AF_XDP sends goes from the process to the interface's queue through the
AF_XDP socket. All else is ordinary C in user space.

The program goes away with the process, even when that is killed, because it is attached through a link that the process
holds. One that is already on the interface is left alone, and makes the start fail. Loading it needs root, or the
capabilities for it. `--generic-xdp` attaches it above the interface's driver, for a driver without XDP; that is slower
on a real network card.

**The host's firewall does not see this traffic.** What AF_XDP receives and sends passes by iptables, nftables and
`tcpdump`, so a rule that drops a port does nothing for one that xdperon has opened. Restrict it outside the host, as
with EC2's security groups. What the kernel still carries, such as Aeron's first datagrams to a peer, is filtered as
usual: a rule may stop those alone.

## Building and testing

`make check` works from any host with docker. It builds in an Ubuntu 24.04 container and runs every mix of transports
between two network namespaces, then compares every byte of what two AF_XDP sockets send each other, at all lengths and
with the send buffers filled. The latencies it prints are of a virtual link and say nothing about a real network.

On a Linux host:

```sh
sudo apt-get install clang gcc make libbpf-dev libxdp-dev linux-libc-dev
make                      # build/libxdperon.a, and the tools build/xdperon-check, -ping and -capture
```

It needs root, or [three capabilities](doc/ordinary-user.md), for loading the XDP program, and Linux 5.11 or later for
`--busy-poll` with AF_XDP.

## Checking a host

`xdperon-check` tells whether AF_XDP will work on an interface, and what to do if not:

```sh
sudo build/xdperon-check --interface ens5
```

It looks at the kernel, the privileges, the memory that may be locked, the address, a VLAN or bond, the MTU, the queues,
and whether an XDP program is there already. It exits with 1 when something would keep xdperon from starting. Without
options it takes the `XDPERON_` variables of [Aeron's transport](#with-aeron), so run it as the same user and with the
same settings as the driver.

It changes nothing. What the network card's driver can do, it knows only from what that driver says. **`--open` tells
for certain**: it opens AF_XDP and closes it again, which can interrupt the interface for a moment, so do not use it on
a host at work.

## Measuring with xdperon-ping

```sh
sudo build/xdperon-ping pong --interface ens5 --transport xdp
sudo build/xdperon-ping ping --interface ens5 --transport xdp --peer 10.0.0.12 --rate 100000
```

- **`--rate N`** is open loop: each ping is timed from when it was due, so a stall counts against every ping due during
  it. Without it the next ping goes out when the reply is in.
- **`--busy-poll USEC`** has the polling thread run the driver's receive processing instead of waiting for interrupts.
  Leave it out with zero-copy on ENA, where it is slower: the program's own loop already runs that processing.
- **`--copy off`** refuses to run without zero-copy. The first line printed says which mode was bound.
- **`--address-interface NAME`** is for a network card whose packets belong to another interface, which has the IP
  address, such as a port of a bridge. `--interface` is then the card, where the program is attached, and this the
  other. Or it is a [VLAN](#with-a-vlan) of the card, as in `--interface ens5 --address-interface ens5.100`. A bond as
  `--interface` is refused, as all that arrives would be lost. Give its active port, and the bond as the address's
  interface. Aeron's transport does take a bond, and [follows it](#with-a-bond).
- `build/xdperon-ping --help` lists the rest.

The two sides are independent, so `udp` on one and `xdp` on the other works too.

## In another program

The AF_XDP code is in `core/`, apart from Aeron and `xdperon-ping`, which both link it as `build/libxdperon.a`. Its
interface is `core/transport.h`; the eBPF program is inside the library. A program that uses it links `-lxdp -lbpf` too:

```sh
cc -I core program.c build/libxdperon.a -lxdp -lbpf
```

C++ programs can include the headers as they are.

`examples/datagrams.c` is a whole program: one side sends back what it gets, the other sends a text and waits for it.
Each needs a host of its own:

```sh
make build/datagrams
sudo build/datagrams ens5 40200                            # on 10.0.0.12
sudo build/datagrams ens5 40201 10.0.0.12 40200 "a text"   # on the other host
```

- **It carries datagrams and no more**: nothing is sent again, put in order or slowed down for the receiver.
- **One thread polls and sends.** Only adding and removing ports is safe from others. Which core it runs on is the
  program's to choose.
- **One `xsk_open` for each interface**, as each attaches its own XDP program. It receives on one queue, or on all with
  `ALL_QUEUES`, and sends on the first.
- **The caller finds MAC addresses**, with `resolve_mac` or by learning them from what arrives, as `core/peers.h` does.
- **A payload that does not fit the interface's MTU is refused.** `xsk_max_payload` gives the most, from the MTU at the
  time of opening, 3,798 bytes at the most. A smaller MTU further on is for the caller to know.
- **The library prints nothing** but in `xsk_report`. `xsk_error` says why something failed, and `xsk_description` what
  was opened. libbpf's own messages go where the program sends them.
- **Its packets can be captured** if the program opens a file with `capture_open` of `core/capture.h`, gives it to
  `xsk_open`, and calls `capture_look` every second.
- **It does not reserve ports.** The kernel may give the same one to another program.

## With Aeron

`build/libxdperon_aeron.so` is the same AF_XDP code as a transport for Aeron's C media driver. The driver loads it by
name and needs no change; clients, channels and the protocol stay as they are, and a driver on UDP at the other end
does not notice. It is tried with Aeron 1.54.4, between network namespaces and between two EC2 hosts.

`AERON="1.54.4 <commit>" ec2/session.sh up` builds Aeron on EC2 hosts, and `ec2/session.sh aeron` measures it there.

```sh
make aeron AERON=../aeron   # a source tree of the driver's own release: its structures are compiled in

sudo env AERON_DRIVER_DYNAMIC_LIBRARIES=$PWD/build/libxdperon_aeron.so \
    AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport \
    AERON_THREADING_MODE=SHARED_NETWORK XDPERON_INTERFACE=ens5 aeronmd
```

The driver need not run as root: [`doc/ordinary-user.md`](doc/ordinary-user.md) has a systemd service for an ordinary
user with three capabilities. The applications need none.

| Variable | Meaning |
| --- | --- |
| `XDPERON_INTERFACE` | Required: the interface to use, or an active-backup [bond](#with-a-bond) |
| `XDPERON_ADDRESS_INTERFACE` | The interface that has the address, when that is another: see `--address-interface` above |
| `XDPERON_QUEUE` | One queue of the interface to use; unset, it receives on all |
| `XDPERON_COPY` | `off` to insist on zero-copy, as is best where latency matters; `on` to copy; `auto`, the default, takes either |
| `XDPERON_BUSY_POLL_US`, `XDPERON_GENERIC_XDP=1` | As the options of `xdperon-ping` |
| `XDPERON_REPORT=1` | Prints on closing what AF_XDP and the kernel each carried |
| `XDPERON_COUNTER_TYPE` | The type of its counters, 7880 unless another program on the driver has that or the next |

The driver's counters, which `AeronStat` shows while it runs, include xdperon's own (type 7880):

| Counter, after `xdperon:` | What it tells |
| --- | --- |
| open channels left to the kernel | AF_XDP cannot carry these: each has a counter of its own, below |
| channel left to the kernel: *address*, *reason* | One such channel, for as long as it is open. A multicast publication's address is one above its group's |
| datagrams sent by AF_XDP, by the kernel | Many by the kernel: AF_XDP cannot carry them, or the peer is silent |
| datagrams received by AF_XDP, by the kernel | The same for receiving |
| datagrams on another queue, left to the kernel | Unset `XDPERON_QUEUE`; or the interface has got more since |
| datagrams dropped, with a wrong checksum | Damage on the way, or a virtual link's unfinished checksums, as below |
| datagrams dropped by the kernel before AF_XDP | The driver does not keep up, in copy mode |
| packets dropped by the interface, of any traffic | The same with zero-copy, where the network card drops them; other traffic's count too |
| datagrams dropped, for a channel just closed | Harmless |
| times that no send buffer was free | The network card does not keep up |
| AF_XDP is lost 0, down 1, copying 2, zero-copy 3 | **The one to watch.** At 0 the kernel carries everything, as when the interface was replaced: see below; at 1 the interface is down |
| times that the kernel refused to send for AF_XDP | Grows when AF_XDP is lost |

The network thread writes them. The sent and received ones are exact at any moment; the others may be a second old. That
second's update costs the thread a few microseconds.

When AF_XDP is lost or its interface goes down, Aeron's error log says so too, which `ErrorStat` shows, and its count of
errors goes up. A client finds the state by the type 7880 and the registration id 11, `XDPERON_STATE_ID` in
`aeron/xdperon_counters.h`.

- **Every channel also has its UDP socket.** It reserves the port, and carries what AF_XDP does not: other interfaces,
  loopback, multicast, IPv6, datagrams larger than the MTU or than 3,400 bytes, and channels that ask for media
  timestamps. Such channels work all the same, only slower: see below for how a client can tell.
- **Peers' MAC addresses are learned from what they send.** The first datagrams to a peer go through the kernel, which
  resolves the address, and so do those to a peer not heard for two seconds. This also covers gateways and a peer that
  moves to another host.
- **The network must be trusted.** Whatever arrives at an open port is believed about its sender, so one datagram with a
  forged source address sends that peer's traffic to another MAC address, until the peer is next heard or for two
  seconds. Static ARP entries do not prevent it, as AF_XDP does not use them. Keep the ports out of reach of hosts that
  you do not trust.
- **A smaller MTU on the way is respected.** Once a router says that a datagram was too long, the kernel splits such to
  that peer from then on, as over UDP, and AF_XDP still carries the shorter ones. The driver looks at the route once a
  second for each peer, so those sent before it does are lost, and Aeron sends them again. That happens anew when the
  kernel forgets the path's MTU, after 10 minutes by default. A smaller `AERON_MTU_LENGTH` avoids it, and is faster.
- **The driver must be of the release that the library was built for**, as its structures are compiled in. Another is
  refused at the start, by its version number: a changed Aeron with the same number is not noticed.
- **The sender and receiver must share a thread**, as they share the AF_XDP sockets. The threading mode `DEDICATED` is
  refused.
- **Pin the network thread to a core of its own**, away from those that take the interface's interrupts, as xdperon pins
  nothing: with `AERON_SENDER_CPU_AFFINITY=<core>`, or with `taskset` once the driver runs.
- **A channel's socket is looked at every few milliseconds**, as each look is a system call, and on every pass while it
  has something to give. So the first datagram that comes that way may wait: one from this host to its own address, or
  one that arrives on another queue than `XDPERON_QUEUE`.
- **AF_XDP comes back by itself** when its interface was taken away and another of the same name came, or when the XDP
  program was taken off. Until then the kernel carries everything. The driver notices within a second and tries once the
  interface is up with the address that it had. If that fails, the reason is in Aeron's error log, and the driver tries
  again after 1 s, 2 s and so on up to 64 s, as each attempt can interrupt the interface: on EC2
  for [12 to 44 ms](doc/measurements.md#aeron-after-the-changes-of-2-january). An interface that returns with another
  name or address needs a restart of the driver.
- **Damaged datagrams are dropped**, by their IP and UDP checksums, as the kernel would. A counter shows how many.
  A kernel that sends over a virtual link, such as veth, may leave the checksum unfinished, and then all of its
  datagrams are dropped: turn that off at the sender with `ethtool -K <interface> tx off`.
- `AERON_SOCKET_SO_RCVBUF` still limits the receiver window, though AF_XDP does not use that buffer.
- **The type of service is sent as Aeron has it**, from `AERON_SOCKET_TOS` or a channel's `so-tos`, so a network can give
  Aeron's datagrams priority by their DSCP. The value is that of the whole byte: 184 for expedited forwarding.

### With a bond

Name the bond in `XDPERON_INTERFACE`, as in `XDPERON_INTERFACE=bond0`. AF_XDP is then open on each of its ports from the
start, and the driver uses the one that the bond does. It looks 100 times a second, so it follows within about 10 ms of
the bond's own change. How soon the bond changes is up to the bond: see its `miimon`. Aeron sends again what was lost
meanwhile. Each change is in Aeron's error log.

- The bond's mode must be `active-backup`, and its `fail_over_mac` not `follow`. Others are refused.
- It takes up to four ports. One that is added later is not used until the driver starts again: while the bond uses it,
  the kernel carries everything.
- A port that AF_XDP cannot open is no reason not to start, unless it is the one in use. The reason is in Aeron's error
  log, and it is tried again. `XDPERON_COPY=off` holds for each port.
- Each port takes 16 MB for packets, and 8 MB more for each queue after its first. `xdperon-check` looks at all ports.
- The driver's counters are the sums of all ports, and the state is that of the one in use.

**This was tested on virtual links only**, with every byte of a stream compared, and not on real network cards.

### With a VLAN

Name the card, or the bond, in `XDPERON_INTERFACE` and the VLAN's interface in `XDPERON_ADDRESS_INTERFACE`, as in
`XDPERON_INTERFACE=ens5 XDPERON_ADDRESS_INTERFACE=ens5.100`. xdperon finds the VLAN's number, and sends and receives with
its tag. None of this is needed where the switch adds and takes off the tags, and the host sees none.

- **The network card must leave the tags on what it receives**: `ethtool -K ens5 rxvlan off`, for each port of a bond.
  xdperon refuses to start otherwise. If it is turned on later, the kernel carries everything.
- Only datagrams with the VLAN's tag are taken. Those of other VLANs or without a tag are left to the kernel, even if
  they are for the same address and port.
- The tag's priority is always 0, whatever the interface's `egress-qos-map` says.
- A VLAN within a VLAN is refused. One of the protocol 802.1ad is not noticed, and the kernel carries everything.

**This was tested on virtual links only**, and not on real network cards.

### Capturing packets

`tcpdump` on the host does not see what AF_XDP carries. `xdperon-capture` writes it to a file that `tcpdump` and
Wireshark read. It can start and stop at any time while the driver runs, and needs no setting of it:

```sh
build/xdperon-capture --write orders.pcapng --seconds 60
tcpdump -nn -r orders.pcapng
build/xdperon-capture --write - | tcpdump -nn -r - udp port 20123   # to look on
```

- Run it as the driver's user or as root; it needs no capabilities. It finds the driver by `--aeron-dir`, or as Aeron's
  own tools do, by `AERON_DIR` or the usual directory.
- **The driver never waits for it.** What does not fit the 32 MB between the two is left out and counted. The tool says
  how many frames that was, writes it to the file, and then ends with the status 2.
- The file has whole frames, with their VLAN tags, direction and network card. Anyone who can read it can read the
  messages, so only its owner can at first. It is never written over an older one, and ends at 1,000 MB, or
  `--max-size`.
- The times are those at which xdperon took a batch of datagrams from the card, or gave it one to send. They are of the
  host's clock, not of the network card's.
- It has only what AF_XDP carried. For what the kernel does, such as
  [the first datagrams to a peer](#which-channels-are-left-to-the-kernel), run `tcpdump` on the interface as well.
- One can run for each driver at a time. A driver with no capture running does nothing for it but look once a second
  whether one has come. What a capture costs in latency is not measured.

### Which channels are left to the kernel

Each channel that AF_XDP cannot carry at all has a counter of its own while it is open, with the address and the reason
in its label. The driver prints the first hundred too. A client can list them, or ask about one address, with Aeron's
counters API:

```java
final CountersReader counters = aeron.countersReader();
if (counters.findByTypeIdAndRegistrationId(7880, 0) == CountersReader.NULL_COUNTER_ID)
{
    // Not xdperon, or it was given another XDPERON_COUNTER_TYPE: the rest would find nothing.
}
counters.forEach((counterId, typeId, key, label) ->
{
    if (typeId == 7881 && label.startsWith("xdperon: ") && counters.getCounterValue(counterId) == 1)
    {
        System.out.println(label); // key.getInt(0) is the port, and key.getInt(4) the reason
    }
});

// 224.1.1.1 port 7003. IPv6 addresses do not fit, and are only in the list.
final int id = counters.findByTypeIdAndRegistrationId(7881, 0xE0010101L << 16 | 7003);
```

`aeron/xdperon_counters.h` has the numbers and the reasons for C and C++, and makes the id of an address. Whole programs
are `examples/KernelChannels.java` and `examples/kernel_channels.c`, which `make build/kernel-channels AERON=../aeron`
builds. A channel whose larger datagrams alone go through the kernel is not listed: those only show in "datagrams sent
by the kernel".

### Testing it

`sudo test/aeron.sh <aeron's binaries> build/libxdperon_aeron.so build/content` runs Aeron's own samples between two
drivers, and `test/content.c`, which compares every byte: over a network that loses, repeats, reorders and damages
packets, and while channels are opened and closed beside a stream. It needs Aeron's CMake build, `make build/content`,
`ethtool`, and about 1 GB in `/dev/shm`. `make aeron-sanitized` builds the transport with a memory checker for it.
GitHub runs it all on each pull request.

`sudo test/cluster.sh <aeron's binaries> build/libxdperon_aeron.so <seqeron> <flat|routed> xdp` runs a three-member
[seqeron](https://github.com/FredrikJDahlberg/seqeron) cluster, an Aeron Cluster, on simulated hosts in one subnet or
three. It drops 1 % of the packets, kills the leader's driver and cuts the leader off, and a producer must still see
every message once, in order. It needs Java 21, a seqeron checkout that has `sequencer.externalDriver`, with its uber
jar built, and up to 5 GB in `/dev/shm`.

## On EC2

`ec2/session.sh` does all of this section: `plan` checks the account and creates nothing, `up` launches two instances in
a network of their own, `run` makes the comparison and prints a summary, and `down` removes everything. The instances
terminate themselves after 45 minutes; the free network and key around them stay until `down`. Its header lists the
settings.

With `AERON` set, `aeron` measures Aeron over each transport, and `contents` compares every byte of its messages in both
directions and checks the counters. `limit` raises the rate in small steps until Aeron falls behind, and
`recover` shows how AF_XDP comes back after it was lost. `BASE` names an older commit to measure beside the present
code. A comparison of the two with UDP:

```sh
export AZ=eu-north-1a BASE=11854b0 AERON="1.54.4 ae882895af221bb397874f70c426fd7d73977399"
export ENA_DRIVER="ena_linux_3.0.0 443c002ee8f2e195457414026880806d6a91a788"
export AERON_CONFIGS="aeron-udp aeron-xdp-base aeron-xdp" REPEATS=15
ec2/session.sh plan
ec2/session.sh up && ec2/session.sh contents && ec2/session.sh aeron
ec2/session.sh down
```

By hand:

Attaching an XDP program, and the settings below, can interrupt the interface for a moment, and ssh with it. A second
interface for the test avoids that; give it a subnet of its own, or Linux may send its datagrams through the first.

1. **MTU.** Amazon's driver documentation gives 3,502 bytes as the most for an XDP program like this one, and EC2's
   default is 9,001: `sudo ip link set ens6 mtu 1500`.
2. **Queues.** xdperon receives on all of the interface's queues, 16 at the most, with one thread. Each takes 8 MB and a
   little time in every poll, or a system call with `--busy-poll`, so give the interface no more than its other traffic
   needs: `sudo ethtool -L ens6 combined 1` is the fastest. With two, p50 over Aeron was 1 to 2 µs higher, as
   [measured](doc/measurements.md#aeron-receiving-on-two-queues). ENA's older drivers take an XDP program only with at
   most half of the queues that the interface can have; 3.0.0 takes it with all 16. To use one of several, name it with
   `--queue` and steer the port there with `ethtool -N`, which ENA supports from Nitro v5 on. When datagrams arrive on
   a queue without a socket, the counters printed at the end name it.
3. **Zero-copy.** Amazon's own ENA driver has it, re-enabled in 2.13.0. The one in Ubuntu's 7.0.0-1021-aws
   kernel does not. `ethtool -i ens6` shows the version, and `--copy off` tells for certain. `up` builds and loads
   Amazon's when `ENA_DRIVER` names a release and its commit. Loading it brings the MTU back to 9,001.
4. **UDP buffers.** `sudo sysctl net.core.rmem_max=2097152`, or the program says that its buffer was capped.
5. **Cores.** Run each side under `taskset`, away from the cores that take the interface's interrupts.

Attaching an XDP program makes ENA forget its interrupt settings, so set them again once both sides have started. The
runs to make are in [`doc/measurements.md`](doc/measurements.md#the-comparison).

## Limits

For `xdperon-ping`: IPv4 without options, one peer on the same subnet (or `--peer-mac` with the gateway's address), and
payloads of 24 to 1,458 bytes.

Not tested: more than two queues under load on a real network card, the speed on [network cards](#network-cards) other
than ENA, and more than three hosts on a real network.

## License

Apache License 2.0, see `LICENSE`. The eBPF program, `core/bpf/xdperon.bpf.c`, is under the BSD 2-Clause License
(`core/bpf/LICENSE-BSD`) or version 2 of the GPL instead, at your choice, as it tells the kernel.

Both allow private and commercial use, also in closed-source products. If you distribute binaries:

- **Include `LICENSE`, `NOTICE` and `core/bpf/LICENSE-BSD`.** The binaries contain the eBPF program, and small parts of
  the headers of libbpf and libxdp, which are used under the BSD 2-Clause License.
- **Link libxdp dynamically**, as the Makefile does where the shared library is installed. The static `libxdp.a` also
  contains eBPF programs under version 2 of the GPL alone, which xdperon does not use.
