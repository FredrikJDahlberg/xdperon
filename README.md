# xdperon

Meant to become an AF_XDP transport for the Aeron C media driver. So far it is `xdperon-ping`, which measures how much
AF_XDP would save: the round-trip latency of UDP datagrams between two hosts, over an ordinary kernel socket or over
AF_XDP, with the same code around both.

## Results

Round trips in µs between two c6in.8xlarge in one placement group, 29 December 2026, at 100k messages of 100 bytes a
second. Medians of five 10 s runs, or three for the last UDP row. Ubuntu's `ena` driver, kernel 7.0.0-1021-aws.

| Transport | p50 | p99 | p99.9 |
| --- | --- | --- | --- |
| UDP, the host's default settings | 81 | 121 | 133 |
| UDP, no interrupt delay | 36 | 57 | 73 |
| UDP, no interrupt delay, `--busy-poll 50` | 25 | 42 | 58 |
| UDP, no interrupt delay, `net.core.busy_read=50` | 24 | 36 | 55 |
| AF_XDP in copy mode, no interrupt delay | 32 | 72 | 88 |
| AF_XDP in copy mode, no interrupt delay, `--busy-poll 50` | 39 | 72 | 83 |

So far host settings gain more than AF_XDP does. Its best case, zero-copy, is not measured: this driver refuses it.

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
   kernel does not. `ethtool -i ens6` shows the version, and `--copy off` tells for certain.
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

Compare E with the best of B and C, not with A. Read the original settings with `ethtool -c ens6` first, to put them back.

## Limits

IPv4 without options, one queue, one peer on the same subnet (or `--peer-mac` with the gateway's address), and payloads
of 24 to 1,458 bytes. Received checksums are not verified.

Not tested: zero-copy, and network cards other than ENA.

## License

Apache License 2.0, see `LICENSE`.
