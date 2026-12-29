// SPDX-License-Identifier: Apache-2.0
// One UDP endpoint, over a kernel socket or AF_XDP. For one thread; nothing blocks.
#ifndef XDPERON_TRANSPORT_H
#define XDPERON_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "packet.h"

#define MAX_PAYLOAD 1458 // a 1,500-byte Ethernet frame, less the headers

struct transport_options
{
    const char* interface;
    uint32_t local_ip;   // network byte order
    uint16_t local_port; // network byte order
    uint32_t queue;
    int busy_poll_us; // 0 leaves receive processing to interrupts
    bool generic_xdp; // the kernel's slow XDP path, for drivers without XDP
    enum
    {
        COPY_AUTO,
        COPY_FORCE,
        COPY_ZERO
    } copy;
};

typedef void (*transport_handler)(void* context, const struct packet_address* from, uint8_t* payload, size_t length);

struct transport
{
    // Polls once, giving each datagram received to the handler. The handler may send.
    void (*poll)(struct transport* self, transport_handler handler, void* context);
    // Returns false when there is no room; try again after a poll.
    bool (*send)(struct transport* self, const struct packet_address* to, const uint8_t* payload, size_t length);
    // Prints counters that explain missing datagrams.
    void (*report)(struct transport* self);
    void (*close)(struct transport* self);
};

// Each exits the process with a message when it cannot open.
struct transport* udp_open(const struct transport_options* options);
struct transport* xsk_open(const struct transport_options* options);

// Fills in the MAC address of an IPv4 neighbour on the interface, asking for it if need be.
bool resolve_mac(const char* interface, struct packet_address* peer);

__attribute__((noreturn, format(printf, 1, 2))) void fail(const char* format, ...);

#endif
