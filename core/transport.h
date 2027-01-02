// SPDX-License-Identifier: Apache-2.0
// The interface of libxdperon.a: one UDP endpoint over AF_XDP. For one thread; polling and sending do not block.
#ifndef XDPERON_TRANSPORT_H
#define XDPERON_TRANSPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "packet.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ALL_QUEUES (-1)   // receives on every queue of the interface, and sends on the first
#define XSK_MAX_QUEUES 16 // for ALL_QUEUES: each adds 8 MB and a little to every poll

struct capture;

struct transport_options
{
    const char* interface;
    uint32_t local_ip;   // network byte order
    uint16_t local_port; // network byte order
    uint16_t vlan;       // that the address is on, see find_vlan, or 0
    int queue; // of the interface, or ALL_QUEUES
    int busy_poll_us; // 0 leaves receive processing to interrupts
    bool generic_xdp; // the kernel's slow XDP path, for drivers without XDP
    enum
    {
        COPY_AUTO,
        COPY_FORCE,
        COPY_ZERO
    } copy;
    struct capture* capture; // see capture.h, or NULL. It must know the interface, and outlive the transport
};

typedef void (*transport_handler)(void* context, const struct packet_address* from, const struct packet_address* to,
                                  uint8_t* payload, size_t length);

struct transport;

// Returns NULL when it cannot open, and xsk_error() says why. Without a local port it receives nothing until one is
// added.
struct transport* xsk_open(const struct transport_options* options);
const char* xsk_error(void);
void xsk_close(struct transport* self);

// Polls once, giving each datagram received to the handler. The handler may send.
void xsk_poll(struct transport* self, transport_handler handler, void* context);

// Returns false when there is no room; try again after a poll.
bool xsk_send(struct transport* self, const struct packet_address* to, const uint8_t* payload, size_t length);

// Prints counters that explain missing datagrams.
void xsk_report(struct transport* self);

// What was opened: the interface, its queues, and whether it is zero-copy.
const char* xsk_description(const struct transport* self);

// The longest payload that can be sent: what fits the MTU that the interface had when the transport was opened, and
// 3,798 bytes at the most, or 3,794 on a VLAN. Longer ones that arrive are left to the kernel. A path through routers
// may take less: they drop what is too long, as nothing is fragmented, and only the kernel is told.
size_t xsk_max_payload(const struct transport* self);

// One AF_XDP socket serves many ports of its local address. These two may be called from any thread.
bool xsk_add_port(struct transport* self, uint16_t port);
void xsk_remove_port(struct transport* self, uint16_t port);

// Like xsk_send, but from a port and with a type of service (the IP header's byte) of choice, and nothing need leave
// before xsk_flush. Both also return false, always, for a payload longer than xsk_max_payload.
bool xsk_queue(struct transport* self, uint16_t from_port, uint8_t type_of_service, const struct packet_address* to,
               const uint8_t* payload, size_t length);
void xsk_flush(struct transport* self);

// Whether that many datagrams can be queued now, for a caller that must queue all of them or none.
bool xsk_has_room(struct transport* self, uint32_t count);

enum xsk_state
{
    XSK_LOST,      // the interface is gone, or the XDP program was taken off it: close this one and open another
    XSK_DOWN,      // the interface is down, and AF_XDP goes on when it is up again
    XSK_COPYING,   // works, without zero-copy
    XSK_ZERO_COPY  // works
};

// The state, and totals since the socket was opened. The strays and what the kernel dropped for each queue take a
// system call each to read, the state two, and what the interface dropped three. The others cost nothing.
struct xsk_counts
{
    enum xsk_state state;   // now
    uint64_t wake_failures; // times that the kernel refused to send what was queued, other than for being busy
    uint64_t damaged; // received with a wrong checksum
    uint64_t full;    // times that there were too few send buffers
    uint64_t dropped; // by the kernel, on their way to the socket; with zero-copy the interface drops them instead
    uint64_t strays;  // left to the kernel, as they came on a queue without a socket
    // Packets of any traffic, xdperon's or not, by the interface's own count. It may have those of `dropped` too.
    uint64_t interface_dropped;
};
void xsk_count(struct transport* self, struct xsk_counts* counts);

// Reads the interface's IPv4 address, in network byte order. Returns false, with errno set, when it has none.
bool find_interface_ip(const char* interface, uint32_t* ip);

// Whether the interface is there and up.
bool is_interface_up(const char* interface);

// Whether the interface is a bond. AF_XDP opens on one and then loses all that arrives, which is on its ports' queues.
bool is_bond(const char* interface);

// Reads one of a bond's settings, such as "mode", as the kernel shows it, without the line's end.
bool read_bond(const char* bond, const char* setting, char* text, size_t size);

// Why AF_XDP cannot follow this bond from port to port, or NULL if it can. It is to use one port at a time, each with a
// MAC address that it keeps.
const char* find_bond_fault(const char* bond);

// The VLAN that the datagrams of address_interface are on when they pass the interface: 0 without one, and -1 for a
// VLAN within a VLAN, which AF_XDP cannot carry here.
int find_vlan(const char* address_interface, const char* interface);

// Whether the network card takes VLAN tags off what it receives. Nothing on a VLAN reaches AF_XDP then.
bool strips_tags(const char* interface);

// Fills in the MAC address of an IPv4 neighbour on the interface, asking for it if need be.
bool resolve_mac(const char* interface, struct packet_address* peer);

#ifdef __cplusplus
}
#endif

#endif
