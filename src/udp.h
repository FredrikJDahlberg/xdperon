// SPDX-License-Identifier: Apache-2.0
// xdperon-ping's kernel socket, to compare AF_XDP with.
#ifndef XDPERON_UDP_H
#define XDPERON_UDP_H

#include "../core/transport.h"

// Exits the process with a message when it cannot open.
struct transport* udp_open(const struct transport_options* options);

#endif
