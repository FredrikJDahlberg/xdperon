# The DPDK prototype

`make dpdk` builds `build/xdperon-ping-dpdk`: `xdperon-ping` with one more transport, `dpdk`. It is there to find out
whether [DPDK](https://www.dpdk.org) saves enough over AF_XDP to be worth a transport for Aeron. By what was
[measured on EC2](measurements.md#dpdk) it does not: a round trip was 1 to 2 µs shorter, of 18, and the highest rate was
the same. Nothing else in xdperon needs DPDK.

DPDK drives the network card from the process, without the kernel. On most cards, ENA among them, it takes the whole
interface: the kernel no longer sees it, so **do not give it the interface that ssh uses**.

| | AF_XDP | The prototype |
| --- | --- | --- |
| Other traffic of the interface | Goes to the kernel | Dropped, and counted |
| Peers' MAC addresses | Looked up, or learned from what they send | `--peer-mac`; it answers no ARP either |
| Queues | All, 16 at the most | One |
| MTU | The interface's | 1,500 |
| When the process dies | The interface goes on in the kernel | It is down until a program takes it, or it is bound to its kernel driver again |

Framing and checksums are the same code for both, in software, so that a comparison shows only the way to the card.

## Building and testing

`make check-dpdk` builds it in a container and runs it between two network namespaces, against itself, UDP and AF_XDP.
DPDK then reaches the virtual link through a kernel socket, its `af_packet` driver: this tests xdperon's code, not a
card's driver. On Ubuntu 24.04, which has DPDK 23.11, `make dpdk` also needs `libdpdk-dev` and `pkg-config`.

## On EC2

`ec2/session.sh` compares it with AF_XDP and UDP when `DPDK` names a commit of DPDK's kernel modules at `up`:

```sh
export DPDK=9b182be2ee4bf003c892e1312440e1e5d93eff2c
export ENA_DRIVER="ena_linux_3.0.0 443c002ee8f2e195457414026880806d6a91a788"
export CONFIGS="xdp dpdk dpdk-large" REPEATS=3
ec2/session.sh plan
ec2/session.sh up && ec2/session.sh run
BURST=16 RATES="1000000 2000000 3000000" SECONDS_EACH=4 ec2/session.sh run
ec2/session.sh down
```

Each host then gets a second interface, in a subnet of its own, and everything is measured on that one. Before each run
`ec2/host.sh` gives it to the kernel's driver or to DPDK, whichever the run needs, so all take the same way through the
network. DPDK reaches the card through `igb_uio` with `wc_activate=1`, as ENA sends with less delay when its memory is
mapped write-combined, which `vfio-pci` does not do by itself. `use_driver` in `ec2/host.sh` shows the steps by hand.

- **`BURST`**, `--burst` of `xdperon-ping`, sends that many datagrams at a time and tells the card once, for AF_XDP and
  DPDK alike. Without it each datagram is a write to the card of its own, which was what limited both at high rates. The
  latencies then include the wait within a burst, so compare them only at the same burst.
- **`dpdk-large`** is DPDK with the setting `large_llq_hdr=1` of its ENA driver. ENA takes the start of a packet with its
  descriptor, 96 bytes by default, and fetches the rest from memory. With this it takes 224, and so all of a 100-byte
  message, which is 142 with its headers. The kernel's driver has a setting of its own, which is left as it comes.

[Measured](measurements.md#with-bursts-and-enas-large-headers), the large headers saved 0.7 µs, and bursts brought AF_XDP
and DPDK to the same highest rate.

## What a transport for Aeron would still need

A way for the interface's other traffic to reach the kernel, which Aeron's transport relies on for the first datagrams
to a peer, ARP, multicast, IPv6 and datagrams above the MTU: probably a virtual interface with the same addresses, which
the polling thread forwards to and from. Then many ports, opened and closed from another thread, and the counters.
