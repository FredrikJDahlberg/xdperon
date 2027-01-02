// SPDX-License-Identifier: Apache-2.0
// The MAC addresses of peers, learned from what they send. For one thread.
#ifndef XDPERON_PEERS_H
#define XDPERON_PEERS_H

#include <stddef.h>
#include <stdint.h>

#include "packet.h"

#ifdef __cplusplus
extern "C" {
#endif

enum
{
    PEER_SETS = 128,
    PEER_WAYS = 8,
    PEER_LIFETIME_MS = 2000
};

struct peer
{
    uint32_t ip; // 0 when free
    uint8_t mac[PACKET_MAC_LENGTH];
    int64_t heard_ms;
    // For the caller, which looks the route up: the longest payload it takes, and when to look again. Both are 0 for
    // a new peer.
    size_t path_payload;
    int64_t path_due_ms;
};

struct peers
{
    struct peer entries[PEER_SETS][PEER_WAYS];
};

// Takes the place of the peer heard least recently when there is no room.
void peers_heard(struct peers* peers, uint32_t ip, const uint8_t* mac, int64_t now_ms);

// Returns NULL for a peer not heard for PEER_LIFETIME_MS: its address may have moved to another machine.
struct peer* peers_find(struct peers* peers, uint32_t ip, int64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif
