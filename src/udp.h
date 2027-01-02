// SPDX-License-Identifier: Apache-2.0
// xdperon-ping's kernel socket, to compare AF_XDP with.
#ifndef XDPERON_UDP_H
#define XDPERON_UDP_H

#include "../core/transport.h"

struct udp;

// Exits the process with a message when it cannot open.
struct udp* udp_open(const struct transport_options* options);
void udp_close(struct udp* self);

// These two are as xsk_poll and xsk_send.
void udp_poll(struct udp* self, transport_handler handler, void* context);
bool udp_send(struct udp* self, const struct packet_address* to, const uint8_t* payload, size_t length);

#endif
