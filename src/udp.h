// SPDX-License-Identifier: Apache-2.0
// xdperon-ping's kernel socket, to compare AF_XDP with.
#ifndef XDPERON_UDP_H
#define XDPERON_UDP_H

#include "../core/transport.h"

// Exits the process with a message when it cannot open.
struct transport* udp_open(const struct transport_options* options);

// Exits the process with a message. In main.c.
__attribute__((noreturn, format(printf, 1, 2))) void fail(const char* format, ...);

#endif
