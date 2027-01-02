// SPDX-License-Identifier: Apache-2.0
// For Aeron clients: how to find the channels that xdperon leaves to the kernel, as AF_XDP cannot carry them. Such a
// channel works all the same, only slower. It has a counter in the media driver while it is open: see
// examples/kernel_channels.c and examples/KernelChannels.java. This header needs neither Aeron nor xdperon's library.
#ifndef XDPERON_COUNTERS_H
#define XDPERON_COUNTERS_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdint.h>

// The counters' types, unless the driver was started with XDPERON_COUNTER_TYPE: then the first is that number, and the
// second is one more. Nobody hands these numbers out, so another program's counters may have the same: xdperon's labels
// begin with XDPERON_LABEL.
//
// xdperon's general counters have the registration ids 0, 1 and so on. If a driver has none with the first type and the
// id 0, it is without xdperon, or has another number. That it shows no channel left to the kernel then means nothing.
enum
{
    XDPERON_COUNTER_TYPE = 7880,
    XDPERON_KERNEL_CHANNEL_TYPE = XDPERON_COUNTER_TYPE + 1
};
#define XDPERON_LABEL "xdperon: "

// The registration id of the counter that tells whether AF_XDP works, and its values. At XDPERON_LOST the kernel
// carries everything until the driver can open AF_XDP again.
#define XDPERON_STATE_ID 11
enum xdperon_state
{
    XDPERON_LOST = 0, // the interface is gone, or the XDP program was taken off it
    XDPERON_DOWN = 1, // the interface is down
    XDPERON_COPYING = 2,
    XDPERON_ZERO_COPY = 3
};

enum xdperon_reason
{
    XDPERON_IPV6 = 1,
    XDPERON_MULTICAST = 2,
    XDPERON_MEDIA_TIMESTAMPS = 3,
    XDPERON_OTHER_ADDRESS = 4 // not one of the interface's that xdperon uses, such as 127.0.0.1
};

// The key of a channel's counter. Its value is 1 while the channel is open. One at 0 is closed, but was not removed.
struct xdperon_channel_key
{
    int32_t port;
    int32_t reason; // enum xdperon_reason
};

// The registration id of a channel's counter, for aeron_counters_reader_find_by_type_id_and_registration_id. An IPv6
// address does not fit, so those channels all have XDPERON_NO_CHANNEL_ID. A multicast publication's address is Aeron's
// control address, one above the group's.
#define XDPERON_NO_CHANNEL_ID (-1)

static inline int64_t xdperon_channel_id(const struct sockaddr_in* address)
{
    return ((int64_t)ntohl(address->sin_addr.s_addr) << 16) | ntohs(address->sin_port);
}

#endif
