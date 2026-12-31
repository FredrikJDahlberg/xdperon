# The DPDK prototype

`make dpdk` builds `build/xdperon-ping-dpdk`: `xdperon-ping` with one more transport, `dpdk`. It is there to find out
whether [DPDK](https://www.dpdk.org) saves enough over AF_XDP to be worth a transport for Aeron. **It has only run over
virtual links, never on a real network card, so nothing is known about its speed.** Nothing else in xdperon needs DPDK.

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

## On a real network card

Not tried yet. On each host, with a second interface for the test at PCI address `0000:00:06.0`:

```sh
sudo apt-get install dpdk
sudo sysctl vm.nr_hugepages=128
sudo modprobe vfio-pci
echo 1 | sudo tee /sys/module/vfio/parameters/enable_unsafe_noiommu_mode # where there is no IOMMU, as on most of EC2
sudo ip link set ens6 down
sudo dpdk-devbind.py --bind=vfio-pci 0000:00:06.0

sudo taskset -c 2 build/xdperon-ping-dpdk pong --transport dpdk --device 0000:00:06.0 --local-ip 10.0.1.12
sudo taskset -c 2 build/xdperon-ping-dpdk ping --transport dpdk --device 0000:00:06.0 --local-ip 10.0.1.11 \
    --peer 10.0.1.12 --peer-mac 02:00:00:00:00:12 --rate 100000    # on the other host
```

`sudo dpdk-devbind.py --bind=ena 0000:00:06.0` gives the interface back to the kernel. ENA sends with less delay when
its memory is mapped write-combined, which `vfio-pci` does not do by itself: see DPDK's guide to its ENA driver before
measuring.

## What a transport for Aeron would still need

A way for the interface's other traffic to reach the kernel, which Aeron's transport relies on for the first datagrams
to a peer, ARP, multicast, IPv6 and datagrams above the MTU: probably a virtual interface with the same addresses, which
the polling thread forwards to and from. Then many ports, opened and closed from another thread, and the counters.
