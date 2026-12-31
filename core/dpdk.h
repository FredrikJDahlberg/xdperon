// SPDX-License-Identifier: Apache-2.0
// A prototype: struct transport over DPDK, which takes the whole interface away from the kernel. In libxdperon_dpdk.a,
// which `make dpdk` builds. For one thread, as AF_XDP's is, and one transport in the life of a process.
#ifndef XDPERON_DPDK_H
#define XDPERON_DPDK_H

#include "transport.h"

#ifdef __cplusplus
extern "C" {
#endif

struct dpdk_options
{
    const char* device;        // a PCI address, or a virtual device such as net_af_packet0,iface=veth0. Settings of
                               // DPDK's driver may follow: 0000:00:06.0,large_llq_hdr=1
    const char* eal_arguments; // more for DPDK's rte_eal_init, separated by spaces, or NULL
    uint32_t local_ip;         // network byte order; the kernel no longer has one for the interface
    uint16_t local_port;       // network byte order
};

// Returns NULL when it cannot open, and dpdk_error() says why. Only datagrams to the local address and port are
// received; all others are dropped, as no kernel is behind this to take them.
struct transport* dpdk_open(const struct dpdk_options* options);
const char* dpdk_error(void);

// The device, its driver and its MAC address, which its peers must be told: nothing here answers ARP.
const char* dpdk_description(const struct transport* self);

// Like send, but nothing need leave before dpdk_flush, which tells the card of all that is queued at once. What it has
// no room for then stays queued, and goes with the next poll or flush.
bool dpdk_queue(struct transport* self, const struct packet_address* to, const uint8_t* payload, size_t length);
void dpdk_flush(struct transport* self);

size_t dpdk_max_payload(const struct transport* self);

#ifdef __cplusplus
}
#endif

#endif
